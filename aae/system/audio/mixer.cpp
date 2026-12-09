/* =============================================================================
 * File: mixer.cpp
 * Component: Audio mixer + playback (XAudio2 backend)
 *
 * Overview
 * --------
 * Hybrid audio system providing two playback paths:
 *   1) Per-voice playback (one IXAudio2SourceVoice per channel) for simple,
 *      low-latency one-shot or looping samples.
 *   2) Lightweight software mixer that mixes MONO/STEREO 8/16-bit PCM into an
 *      interleaved S16 buffer submitted to XAudio2 each frame (no callback).
 *
 * The mixer supports fractional update rates (e.g., 29.97/59.94 fps) via a
 * 32.32 fixed-point samples-per-frame accumulator to eliminate long-term drift.
 * Optional VU meters provide smooth left/right peak levels for UI display.
 *
 * Key Types (see mixer.h)
 * -----------------------
 *   CHANNEL : Runtime state of a logical channel (voice, buffer, loop, vol/pan/pitch).
 *   SAMPLE  : Loaded audio (8/16-bit PCM, mono/stereo) + format metadata.
 *
 * Runtime Model
 * -------------
 *   - Call mixer_init(outputRateHz, fpsExact) once at startup.
 *   - Call mixer_update() once per game/app tick; it fills the next output buffer
 *     and hands it to the streaming backend.
 *   - Use the voice path (sample_start/stop/end) for direct XAudio2 playback,
 *     or use the software-mixer path (sample_start_mixer / stream_*) for mixed or
 *     generated audio that you update every frame.
 *
 * Panning & Volume
 * ----------------
 *   - Pan uses a constant-power style mapping from 0..255 (128 = center) to L/R gains.
 *   - Volume accepts 0..255 (or 0..100 via helpers). A channel's own volume is linear
 *     (vol/255); user levels (master, group knobs) use a squared taper (x*x). The driver sample volume is linear.
 *
 * Threading
 * ---------
 *   - A small audio worker is signaled once per frame to run mixer_update_internal().
 *     Synchronization uses a mutex + condition variable. Optional watchdog logging
 *     helps detect stalls or starvation.
 *
 * Most Important Functions
 * ------------------------
 *   // Initialization & lifecycle
 *   void mixer_init(int rate, double fps);
 *       Initializes mixer state and the XAudio2 streaming backend; computes the
 *       frame buffer capacity from (rate / fps).
 *
 *   void mixer_update();
 *       Mixes all active software-mixer voices into the next interleaved S16 buffer
 *       and submits it to the backend.
 *
 *   void mixer_end();
 *       Shuts down playback, releases voices/buffers, and resets mixer state.
 *
 *   // Sample management (loading/saving)
 *   int  load_sample(const char* archname, const char* filename, bool force_resample = true);
 *       Loads audio into a SAMPLE and registers it; optionally resamples to the
 *       system output rate on load.
 *   void save_sample(int samplenum);
 *       Writes a loaded SAMPLE back to disk as a standard WAV.
 *
 *   // Voice path (direct XAudio2 per-channel playback)
 *   void sample_start(int chanid, int samplenum, int loop);
 *   void sample_stop(int chanid);
 *   void sample_end(int chanid);
 *   int  sample_playing(int chanid);
 *       Create/queue/stop source-voice playback for a channel; query playing state.
 *
 *   void sample_set_volume(int chanid, int volume /0..255/);
 *   void sample_set_freq(int chanid, int freq /Hz/);
 *   void sample_set_pan(int chanid, int pan /0..255, 128=center/);
 *   int  sample_get_volume(int chanid);
 *   int  sample_get_freq(int chanid);
 *   int  sample_get_pan(int chanid);
 *       Per-channel volume/pitch/pan control.
 *
 *   // Software-mixer path (mixed in mixer_update)
 *   void sample_start_mixer(int chanid, int samplenum, int loop);
 *   void sample_stop_mixer(int chanid);
 *   void sample_end_mixer(int chanid);
 *       Start/stop a SAMPLE that will be mixed by the software mixer each frame.
 *
 *   // Simple streaming (producer overwrites a fixed buffer each update)
 *   void stream_start(int chanid, int stream, int bits, int frame_rate);
 *   void stream_start(int chanid, int stream, int bits, int frame_rate, bool stereo);
 *   void stream_update(int chanid, short* data);
 *   void stream_update(int chanid, unsigned char* data);
 *   void stream_stop(int chanid, int stream);
 *       Treat a channel as a ring-updated SAMPLE for live/generated audio.
 *
 *   // Utilities & helpers
 *   int  create_sample(int bits, bool is_stereo, int freq, int len, const std::string& name);
 *       Allocate a SAMPLE buffer for generated/streamed audio and register it.
 *   void resample_wav_8(SAMPLE* s, int new_freq);
 *   void resample_wav_16(SAMPLE* s, int new_freq, bool use_cubic = true);
 *       Load-time/utility resamplers used to conform assets to the output rate.
 *   float mixer_get_master_volume();
 *   void  mixer_set_master_volume(int volumePercent);
 *       Master output gain (implemented by the XAudio2 streaming backend).
 *
 * Dependencies
 * ------------
 *   - XAudio2 streaming backend (XAudio2Stream.*) for buffer submission.
 *   - WAV/MP3/OGG loader (wav_file.*) feeding the SAMPLE structure.
 *   - mixer.h for public API/types; mixer_volume.h for dB/linear conversions.
 *
 * Build Notes
 * -----------
 *   - Windows + XAudio2 (xaudio2redist). Link XAudio2 and include the Windows SDK.
 *
 * Limitations
 * -----------
 *   - Default software path mixes to interleaved S16 stereo.
 *   - Pitch changes on the voice path use XAudio2 FrequencyRatio.
 *
 * ---------------------------------------------------------------------------
 * License (GPLv3):
 *   This file is part of GameEngine Alpha.
 *
 *   <Project Name> is free software: you can redistribute it and/or modify
 *   it under the terms of the GNU General Public License as published by
 *   the Free Software Foundation, either version 3 of the License, or
 *   (at your option) any later version.
 *
 *   <Project Name> is distributed in the hope that it will be useful,
 *   but WITHOUT ANY WARRANTY; without even the implied warranty of
 *   MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 *   GNU General Public License for more details.
 *
 *   You should have received a copy of the GNU General Public License
 *   along with GameEngine Alpha.  If not, see <https://www.gnu.org/licenses/>.
 *
 *   Copyright (C) 2022-2025  Tim Cottrill
 *   SPDX-License-Identifier: GPL-3.0-or-later
 * ============================================================================= */
 // This code was updated with assistance from chatgpt
 // Note for ME: This is the FULL INTEGER version of this code, for AAE only: 8/15/25

#include "mixer.h"
#include "mono_stereo_width.h"
#include "sample_fold.h"
#include "mixer_groups.h"
#include "audio_backend.h"   // IAudioBackend + create_audio_backend(); NOT xaudio2_backend.h
#include "audio_3d.h"
#include "error_wav.h"
#include "emptywav.h"
#include "sys_log.h"
#include <mutex>
#include <vector>
#include <list>
#include <atomic>
#include <cmath>
#include <memory>
#include <cstring>
#include <thread>
#include <condition_variable>
#include <chrono>
#include <climits>
#include <unordered_map>
#include <utility>
#include <deque>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

//----------------------------------------------------------------------------
// Build-time boundary test. mixer.cpp is platform-neutral and must reach the
// audio device ONLY through audio_backend.h. Until Phase 3b it included
// xaudio2_backend.h, which pulls <xaudio2.h> unconditionally - so this file
// could not even be parsed on Linux.
//
// __XAUDIO2_INCLUDED__ is the include guard used by BOTH the Windows SDK's
// xaudio2.h and the redist's xaudio2redist.h - read out of both headers, not
// guessed. Phase 1 shipped three #error guards that could never fire because
// their macro name was assumed; this one was verified to trigger.
//----------------------------------------------------------------------------
#ifdef __XAUDIO2_INCLUDED__
#error "mixer.cpp must not see xaudio2.h - go through IAudioBackend (audio_backend.h)"
#endif

// (A dead `#define HR(hr) if (FAILED(hr)) ...` lived here. FAILED() is a Win32
// macro, so it was the last Windows-ism in this file - never invoked, and
// removed with the guard above rather than left as a trap.)

// OGG and MP3 loading switch on when their decoders sit on the include path
// (stb_vorbis.h plus stb_vorbis.c in the build; minimp3.h and minimp3_ex.h).
// A program without those files, such as AAE, loads WAV only. Define
// AUDIO_NO_OGG or AUDIO_NO_MP3 to leave one out even when its files are there.
#if !defined(OGG_DECODE) && !defined(AUDIO_NO_OGG) && __has_include("stb_vorbis.h")
#define OGG_DECODE
#endif
#if !defined(MP3_DECODE) && !defined(AUDIO_NO_MP3) && \
    __has_include("minimp3.h") && __has_include("minimp3_ex.h")
#define MP3_DECODE
#endif

#ifdef OGG_DECODE
#include "stb_vorbis.h"
#endif

#ifdef MP3_DECODE
#define MINIMP3_IMPLEMENTATION
#include "minimp3.h"
#include "minimp3_ex.h"
#endif

static int SYS_FREQ = 44100;
static int BUFFER_SIZE = 0;

// Exact samples-per-frame bookkeeping. BUFFER_SIZE is the truncated nominal
// (rate / fps); when rate isn't divisible by fps the mixer owes a fractional
// sample every frame, paid back by mixing one extra sample whenever the
// accumulated remainder reaches a whole one. Without this the supply deficit
// is systematic -- at 57 fps (circus) 44100/57 truncates 0.68 samples/frame
// (-0.09%), underrunning the XAudio2 ring roughly every 20 seconds as an
// audible tick.
static int g_spf_rem = 0;    // rate % fps
static int g_spf_fps = 0;    // denominator for the accumulator
static int g_spf_accum = 0;  // running remainder, only touched by the audio thread
constexpr int MAX_CHANNELS = 20;
constexpr int MAX_SOUNDS = 255;
static std::atomic<bool> sound_paused{ false };
static int sound_id = -1;
static int g_master_pct = 80;          // canonical master volume in percent (0..100)
// Group volume bytes (mixer_groups.h). Index by MixerGroup. NONE stays 255.
// Persist across mixer_init/mixer_end: they are user config, reapplied by the
// emulator (AAE_ApplyAudioVolumesFromConfig) at every game start.
static int g_group_vol[MIXER_GROUP_COUNT] = { 255, 255, 255 };

// Driver sample volume (AAE_DRIVER_SAMPLES second argument, MAME Samplesinterface
// volume), LINEAR 0..255, applied to the SAMPLE group only. Separate from the
// per-channel volume so sample_start (resets ch.volume to 255) and
// sample_set_volume cannot wipe it. Reset to 255 by mixer_init; the emulator
// applies the driver's value right after init.
static int g_driver_sample_vol = 255;
static std::mutex audioMutex;
static std::list<int> audio_list;
static std::vector<std::shared_ptr<SAMPLE>> lsamples;
static CHANNEL channel[MAX_CHANNELS];

// Release fade for the software-mixer path, armed by sample_end_mixer and
// applied per OUTPUT SAMPLE by the mix loop: ch.vol walks down by this step
// until it reaches zero, and the channel stops there. That guarantees the
// stop lands at silence no matter what amplitude the sample data holds when
// playback ends - a looped wav cut anywhere else steps to silence and the
// step is an audible click. ch.volume (the set level) is never touched, so
// every start path restores the channel to its configured loudness.
// Zero = no fade active. ~2 frames at 60fps.
constexpr int MIXER_END_FADE_MS = 30;
static double fade_step[MAX_CHANNELS] = {};

// Anti-alias filter for native-rate chip streams (stream_set_native_rate) whose
// rate is above SYS_FREQ: the mix loop decimates them with linear interpolation,
// so anything above SYS_FREQ/2 would alias. MAME-style fix: low-pass the freshly
// written buffer in place at the native rate. 8th-order Butterworth = 4 cascaded
// RBJ biquads (Q 0.5098, 0.6013, 0.9000, 2.5629), fc = 0.45 * SYS_FREQ. State is
// per interleaved channel (mono/stereo) and persists across calls: the stream is
// continuous. Disabled (and cleared) for streams not above the output rate.
// All access is under audioMutex; nothing here allocates.
struct StreamAA {
	static constexpr int kStages = 4;
	bool   enabled = false;
	double b0[kStages] = {}, b1[kStages] = {}, b2[kStages] = {}, a1[kStages] = {}, a2[kStages] = {};
	double z1[2][kStages] = {}, z2[2][kStages] = {};

	void clear()
	{
		for (int c = 0; c < 2; ++c)
			for (int s = 0; s < kStages; ++s) z1[c][s] = z2[c][s] = 0.0;
	}
	void disable() { enabled = false; clear(); }
	void configure(double fs, double fc)
	{
		static const double kQ[kStages] = { 0.5098, 0.6013, 0.9000, 2.5629 };
		const double pi = 3.14159265358979323846;
		const double w0 = 2.0 * pi * fc / fs, cw = std::cos(w0), sw = std::sin(w0);
		for (int s = 0; s < kStages; ++s) {
			const double al = sw / (2.0 * kQ[s]);
			const double a0 = 1.0 + al;
			b0[s] = ((1.0 - cw) * 0.5) / a0;
			b1[s] = (1.0 - cw) / a0;
			b2[s] = b0[s];
			a1[s] = (-2.0 * cw) / a0;
			a2[s] = (1.0 - al) / a0;
		}
		clear();
		enabled = true;
	}
	// One sample through the cascade for interleaved channel c (0 or 1).
	double run(int c, double x)
	{
		for (int s = 0; s < kStages; ++s) {
			const double y = b0[s] * x + z1[c][s];
			z1[c][s] = b1[s] * x - a1[s] * y + z2[c][s];
			z2[c][s] = b2[s] * x - a2[s] * y;
			x = y;
		}
		return x;
	}
	void process16(int16_t* d, uint32_t count, uint32_t chans)
	{
		if (!enabled || chans < 1 || chans > 2) return;
		for (uint32_t i = 0; i < count; ++i) {
			const double y = run((int)(i % chans), (double)d[i]);
			const long v = std::lrint(y);
			d[i] = (int16_t)(v < -32768 ? -32768 : (v > 32767 ? 32767 : v));
		}
		flush();
	}
	void process8(uint8_t* d, uint32_t count, uint32_t chans)
	{
		if (!enabled || chans < 1 || chans > 2) return;
		for (uint32_t i = 0; i < count; ++i) {
			const double y = run((int)(i % chans), (double)d[i] - 128.0) + 128.0;
			const long v = std::lrint(y);
			d[i] = (uint8_t)(v < 0 ? 0 : (v > 255 ? 255 : v));
		}
		flush();
	}
	void flush()
	{
		for (int c = 0; c < 2; ++c)
			for (int s = 0; s < kStages; ++s) {
				if (std::fabs(z1[c][s]) < 1e-20) z1[c][s] = 0.0;
				if (std::fabs(z2[c][s]) < 1e-20) z2[c][s] = 0.0;
			}
	}
};
static StreamAA g_streamAA[MAX_CHANNELS];

// Stream frames handed over by stream_update and not yet mixed. The frame loop
// can run several frames back to back (catch-up after a hitch) before the audio
// thread wakes; each of those frames signals one mix, and each mix must consume
// its own frame. Writing straight into the channel's single buffer lost every
// frame but the newest and then mixed that one several times. Each mix pass
// moves the oldest queued frame into the channel buffer. With nothing queued
// the channel keeps its current buffer (the previous behaviour).
//
// One frame per mix signal: mixer_update seals the frames written since the
// previous signal down to the newest one (stream_seal_frames_locked). A loop
// that writes several frames per mixer_update (uncapped/benchmark mode
// services audio at ~60 Hz) therefore keeps the old behaviour - the newest
// frame plays and the rest are dropped - instead of building a backlog.
// The cap matches the audio thread's catch-up limit; beyond it the oldest frame
// is dropped. Buffers are recycled, so steady state does not allocate.
// All access is under audioMutex.
struct StreamQueue {
	static constexpr size_t kMax = 8;
	std::deque<std::vector<uint8_t>> frames;
	std::vector<std::vector<uint8_t>> spare;
	size_t unsignaled = 0;   // trailing frames written since the last mixer_update
	// True while the channel buffer holds the frame dequeued for THIS mix pass.
	// The mix loop then holds the last sample when it is asked for more than
	// the buffer has, instead of wrapping to sample 0 (see the mix loop).
	bool fresh = false;
	void clear()
	{
		while (!frames.empty()) {
			spare.push_back(std::move(frames.front()));
			frames.pop_front();
		}
		unsignaled = 0;
		fresh = false;
	}
};
static StreamQueue g_streamQ[MAX_CHANNELS];

// The one place a channel's applied linear gain is derived: its own byte
// under its group's byte. Callers hold audioMutex (or are inside a start
// function that already does).
static inline float channel_gain(const CHANNEL& ch)
{
	const int g = (ch.group >= 0 && ch.group < MIXER_GROUP_COUNT) ? ch.group : MIXER_GROUP_NONE;
	if (g == MIXER_GROUP_SAMPLE)
		return mixer_group_channel_gain(ch.volume, g_group_vol[g], g_driver_sample_vol);
	return mixer_group_channel_gain(ch.volume, g_group_vol[g]);
}

// Streaming backend - owns the engine, mastering voice, output source voice,
// ring buffers, and (as of Task 2) the per-channel voice path. mixer.cpp only
// ever holds an opaque VoiceHandle* per channel and routes all voice
// operations through g_backend.
static MonoStereoWidth g_chipWidth;
static std::unique_ptr<IAudioBackend> g_backend;

// See declaration in xaudio2_backend.h.
IAudioBackend* audio_backend_instance() { return g_backend.get(); }

// Positional audio listener (camera) in 2D world coords. Mirrored into
// audio_3d module on every change so the per-frame update can read it without
// querying back.
static float g_listener_x = 0.0f;
static float g_listener_y = 0.0f;
static bool  g_3d_inited = false;

#ifdef USE_VUMETER
// VU METER ONLY
// Smooth peak meters (0..1), written by audio thread, read by main thread.
static std::atomic<float> g_vuL{ 0.0f };
static std::atomic<float> g_vuR{ 0.0f };

// Simple peak meter ballistics: fast attack (take peak immediately) and slow decay.
static inline float vu_decay_step(float prev, float target, float decayFactor)
{
	// Attack: jump up immediately to new peak
	if (target > prev) return target;
	// Release: multiply by decayFactor (~0.90..0.98 per update @60Hz)
	return prev * decayFactor;
}
#endif

// ----------------------
// Thread management
// ----------------------
static std::thread audioThread;
static std::condition_variable audioCV;
static std::mutex audioCVMutex;
static std::atomic<bool> audioThreadExit{ false };
static std::atomic<bool> audioThreadRun{ false };
// FIX: Add flag to track if mixer is initialized (thread is running)
static std::atomic<bool> audioThreadActive{ false };

// Safeguards
static std::atomic<int> queuedFrames{ 0 };
static std::chrono::steady_clock::time_point lastSignalTime;

// Forward declarations
static void mixer_update_internal();
static void stop_channel_locked(int chanid);
static void stream_dequeue_locked(int chanid);
static void stream_seal_frames_locked();

// 0..255 (128=center).
// Uses "Square Root" law for constant power (volume stays consistent across pan).
static inline void mixer_pan_gains(int panByte, float& gainL, float& gainR)
{
	panByte = std::clamp(panByte, 0, 255);

	// Map 0..255 to 0.0..1.0 (approximate PI/2 curve)
	// 0 = Left, 128 = Center, 255 = Right
	float pan = panByte / 255.0f;

	// Constant power calculation
	// Left = cos(pan * PI/2), Right = sin(pan * PI/2)
	// This ensures Left^2 + Right^2 = 1.0 (constant energy)
	float angle = pan * (static_cast<float>(M_PI) / 2.0f);

	gainL = std::cos(angle);
	gainR = std::sin(angle);
}

// -----------------------------------------------------------------------------
// Audio Thread Function
// Waits for a signal each frame, then runs mixer_update_internal().
// Includes timing and watchdog logging.
// -----------------------------------------------------------------------------
static void audio_thread_func() {
	LOG_INFO("Audio thread: started");
	std::unique_lock<std::mutex> lock(audioCVMutex);

	// Idle (paused, menu open, minimized) is reported once when it starts and
	// once when it ends. Logging every 1 s timeout added a line per second for
	// as long as the emulator stayed paused.
	bool idle = false;
	auto idleSince = std::chrono::steady_clock::now();

	while (!audioThreadExit.load(std::memory_order_acquire)) {
		// Wait with timeout to detect long idle times
		bool woke = audioCV.wait_for(lock, std::chrono::seconds(1), [] {
			return audioThreadExit.load(std::memory_order_acquire) || audioThreadRun.load(std::memory_order_acquire);
			});
		
		// Check exit flag immediately after waking
		if (audioThreadExit.load(std::memory_order_acquire)) break;
		
		if (!woke) {
			if (!idle) {
				idle = true;
				idleSince = std::chrono::steady_clock::now() - std::chrono::seconds(1);
				LOG_INFO("Audio thread: idle, no frame signal for >1s (emulator paused?)");
			}
			continue;
		}
		if (idle) {
			idle = false;
			const auto idleMs = std::chrono::duration_cast<std::chrono::milliseconds>(
				std::chrono::steady_clock::now() - idleSince).count();
			LOG_INFO("Audio thread: resumed after %.1f s idle", idleMs / 1000.0);
		}

		// Double-check exit flag before processing
		if (audioThreadExit.load(std::memory_order_acquire)) break;
		
		// Check if we should actually run (audioThreadRun may be false if we woke due to exit)
		if (!audioThreadRun.load(std::memory_order_acquire)) continue;

		// Check if frames are piling up
		if (queuedFrames > 1) {
			LOG_INFO("Audio thread: %d frames queued (main thread may be signaling too fast)", queuedFrames.load());
		}

		// Check how long since last signal
		auto now = std::chrono::steady_clock::now();
		auto delta = std::chrono::duration_cast<std::chrono::milliseconds>(now - lastSignalTime).count();
		if (delta > 50) {
			LOG_INFO("Audio thread: WARNING - late signal detected (%lld ms since last frame)", (long long)delta);
		}

		// Claim ALL pending frame signals BEFORE mixing, and mix once per
		// signal. The frame loop can deliver several mixer_update calls in a
		// tight burst (FrameLimiter passes straight through after a slow
		// frame), and every signal represents one frame of stream audio the
		// drivers have generated -- collapsing a burst to a single mix drops
		// that content (the next stream_update overwrites it unplayed) and
		// leaves the XAudio2 ring unfilled: audible stutter right after
		// load/startup hitches. The old code got this right by accident
		// (mixer_update blocked on the CV mutex through the whole mix, so
		// signals serialized 1:1 with mixes); this keeps the 1:1 pacing
		// without blocking the main thread.
		int pending = queuedFrames.exchange(0);
		audioThreadRun.store(false, std::memory_order_release);
		lock.unlock();

		// A huge backlog (>1 s stall) is stale audio the ring can't hold
		// anyway -- refill the ring and drop the rest, like the old path
		// effectively did via the backend's ring-full skip.
		constexpr int kMaxCatchUpFrames = 8;
		if (pending > kMaxCatchUpFrames) {
			LOG_INFO("Audio thread: %d frames pending, mixing %d (dropping the rest)",
				pending, kMaxCatchUpFrames);
			pending = kMaxCatchUpFrames;
		}
		if (pending < 1) pending = 1; // woken with Run set but no count: mix one

		// Measure execution time
		auto start = std::chrono::high_resolution_clock::now();
		for (int n = 0; n < pending; ++n) {
			mixer_update_internal();
		}
		auto end = std::chrono::high_resolution_clock::now();
		auto elapsed = std::chrono::duration_cast<std::chrono::microseconds>(end - start).count();

		if (elapsed > 2000) { // log if >2ms
			LOG_INFO("Audio thread: mixer_update_internal() x%d took %lld microseconds", pending, (long long)elapsed);
		}

		lock.lock();
	}

	LOG_INFO("Audio thread: exiting");
}

unsigned char Make8bit(int16_t sample)
{
	sample >>= 8;
	sample ^= 0x80;
	return static_cast<uint8_t>(sample & 0xFF);
}

short Make16bit(uint8_t sample)
{
	return static_cast<int16_t>(sample - 0x80) << 8;
}

// -----------------------  RESAMPLING CODE BELOW --------------------------------------------------

// Helper: deinterleave / interleave
template<typename T>
static void deinterleave(const T* src, int frames, int ch, std::vector<std::vector<T>>& chans)
{
	chans.assign(ch, std::vector<T>(frames));
	for (int i = 0; i < frames; ++i)
		for (int c = 0; c < ch; ++c)
			chans[c][i] = src[i * ch + c];
}

template<typename T>
static void interleave(const std::vector<std::vector<T>>& chans, int frames, int ch, T* dst)
{
	for (int i = 0; i < frames; ++i)
		for (int c = 0; c < ch; ++c)
			dst[i * ch + c] = chans[c][i];
}

// 8-bit (unsigned) resample: linear only (robust and cheap)
void resample_wav_8(SAMPLE* sample, int new_freq)
{
	if (!sample || !sample->data8) return;

	const int ch = std::max<int>(1, sample->fx.channels);
	const int in_samples = static_cast<int>(sample->sampleCount);      // total samples (includes both channels)
	const int in_frames = in_samples / ch;
	if (in_frames <= 0 || sample->fx.rate <= 0) return;

	const int out_frames = static_cast<int>((int64_t)in_frames * new_freq / sample->fx.rate);
	if (out_frames <= 0) return;

	// Deinterleave
	std::vector<std::vector<uint8_t>> chans;
	deinterleave(sample->data8.get(), in_frames, ch, chans);

	// Resample each channel
	std::vector<std::vector<uint8_t>> chans_out(ch, std::vector<uint8_t>(out_frames));
	for (int c = 0; c < ch; ++c) {
		linear_interpolation_8(chans[c].data(), chans_out[c].data(), in_frames, out_frames);
	}

	// Interleave to a new owned buffer
	auto out = std::make_unique<uint8_t[]>(out_frames * ch);
	interleave(chans_out, out_frames, ch, out.get());

	// Publish
	sample->data8 = std::move(out);
	sample->data16.reset();
	sample->fx.rate = new_freq;
	sample->dataSize = out_frames * ch;                   // bytes (8-bit)
	sample->sampleCount = out_frames * ch;               // total samples
	sample->fx.avg_bytes_sec = sample->fx.rate * sample->fx.block_align;
	sample->buffer = sample->data8.get();

	LOG_INFO("Resampled 8-bit Sample #%d (%s): %d ch, %d -> %d Hz, %d -> %d frames",
		sample->num, sample->name.c_str(), ch,
		(int)sample->fx.rate, new_freq, in_frames, out_frames);
}

// 16-bit resample: cubic by default for better quality (falls back easy)
void resample_wav_16(SAMPLE* sample, int new_freq, bool use_cubic /*= true*/)
{
	if (!sample || !sample->data16) return;

	const int ch = std::max<int>(1, sample->fx.channels);
	const int in_samples = static_cast<int>(sample->sampleCount);      // total samples (includes both channels)
	const int in_frames = in_samples / ch;
	if (in_frames <= 0 || sample->fx.rate <= 0) return;

	const int out_frames = static_cast<int>((int64_t)in_frames * new_freq / sample->fx.rate);
	if (out_frames <= 0) return;

	// Deinterleave
	std::vector<std::vector<int16_t>> chans;
	deinterleave(sample->data16.get(), in_frames, ch, chans);

	// Resample each channel into owned storage
	std::vector<std::vector<int16_t>> chans_out(ch, std::vector<int16_t>(out_frames));
	for (int c = 0; c < ch; ++c) {
		if (use_cubic)
			cubic_interpolation_16_into(chans[c].data(), in_frames, chans_out[c].data(), out_frames);
		else
			linear_interpolation_16_into(chans[c].data(), in_frames, chans_out[c].data(), out_frames);
	}

	// Interleave to a new owned buffer
	auto out = std::make_unique<int16_t[]>(out_frames * ch);
	interleave(chans_out, out_frames, ch, out.get());

	// Publish
	sample->data16 = std::move(out);
	sample->data8.reset();
	sample->fx.rate = new_freq;
	sample->dataSize = out_frames * ch * sizeof(int16_t);
	sample->sampleCount = out_frames * ch;
	sample->fx.avg_bytes_sec = sample->fx.rate * sample->fx.block_align;
	sample->buffer = sample->data16.get();

	LOG_INFO("Resampled 16-bit Sample #%d (%s): %d ch, %s, %d -> %d Hz, %d -> %d frames",
		sample->num, sample->name.c_str(), ch, (use_cubic ? "cubic" : "linear"),
		(int)sample->fx.rate, new_freq, in_frames, out_frames);
}

// -----------------------  END RESAMPLING CODE --------------------------------------------------

// -----------------------------------------------------------------------------
// load_sample_from_buffer
// Load a WAV sample from a memory buffer containing raw WAV file data.
// The caller is responsible for reading the file into the buffer using their
// own file I/O utilities.
//
// Parameters:
//   data           - pointer to WAV file data in memory
//   size           - size of the data buffer in bytes
//   name           - sample name for identification/logging (optional, can be nullptr
//                    or empty string - will auto-generate "sample_N" if not provided)
//   force_resample - if true, resample to system frequency on load (default: true)
//
// Returns:
//   Sample ID on success (>= 0), -1 on failure
// -----------------------------------------------------------------------------
int load_sample_from_buffer(const uint8_t* data, size_t size, const char* name, bool force_resample)
{
	return load_sample_from_buffer_ex(data, size, name, force_resample, nullptr);
}

// Same as load_sample_from_buffer, but reports through *decode_failed (when
// non-null) that the data was not a decodable WAV and the built-in error.wav
// was registered in its place. The id is still valid in that case - callers
// that need to tell the user about the bad file use the flag.
int load_sample_from_buffer_ex(const uint8_t* data, size_t size, const char* name, bool force_resample, bool* decode_failed)
{
	if (decode_failed) *decode_failed = false;
	if (!data || size == 0) {
		LOG_ERROR("load_sample_from_buffer: invalid buffer (data=%p, size=%zu)", (const void*)data, size);
		return -1;
	}

	auto sample = std::make_shared<SAMPLE>();

	// WavLoadFileInternal returns 1 on success, 0 on failure -- it is NOT an
	// HRESULT. Testing it with FAILED() never fired, so a bad WAV was
	// registered as Loaded with null PCM data and the error.wav fallback was
	// dead code.
	int result = WavLoadFileInternal(const_cast<unsigned char*>(data), static_cast<int>(size), sample.get());

	if (result == 0) {
		LOG_ERROR("Error loading WAV from buffer: %s", name ? name : "(unnamed)");
		if (decode_failed) *decode_failed = true;
		// Fallback to error.wav if provided
		result = WavLoadFileInternal(error_wav, sizeof(error_wav), sample.get());
		if (result == 0) {
			LOG_ERROR("Failed to load fallback error.wav");
			return -1;
		}
	}

	sample->state = SoundState::Loaded;

	// Use provided name if valid; the auto-generated fallback needs the id,
	// which isn't assigned until registration below.
	if (name && name[0] != '\0') {
		sample->name = name;
	}

	// A 2-channel file with identical channels is mono content: fold it to mono
	// so soundbar widening applies (docs/audio-soundbar-widening.md). Before
	// the resample so it only processes one channel.
	if (sample->fx.channels == 2 && sample->sampleCount >= 2) {
		const size_t frames = sample->sampleCount / 2;
		bool folded = false;
		if (sample->fx.bits == 16 && sample->data16) {
			std::vector<int16_t> mono;
			if (fold_dual_mono_16(sample->data16.get(), frames, mono)) {
				auto out = std::make_unique<int16_t[]>(frames);
				std::memcpy(out.get(), mono.data(), frames * sizeof(int16_t));
				sample->data16 = std::move(out);
				sample->data8.reset();
				sample->buffer = sample->data16.get();
				sample->dataSize = (uint32_t)(frames * sizeof(int16_t));
				folded = true;
			}
		}
		else if (sample->fx.bits == 8 && sample->data8) {
			std::vector<uint8_t> mono;
			if (fold_dual_mono_8(sample->data8.get(), frames, mono)) {
				auto out = std::make_unique<uint8_t[]>(frames);
				std::memcpy(out.get(), mono.data(), frames);
				sample->data8 = std::move(out);
				sample->data16.reset();
				sample->buffer = sample->data8.get();
				sample->dataSize = (uint32_t)frames;
				folded = true;
			}
		}
		if (folded) {
			sample->sampleCount = (uint32_t)frames;
			sample->fx.channels = 1;
			sample->fx.block_align = (uint16_t)(sample->fx.bits / 8);
			sample->fx.avg_bytes_sec = sample->fx.rate * sample->fx.block_align;
			LOG_INFO("Sample '%s': 2-channel file with identical channels folded to mono (eligible for soundbar widening)",
				sample->name.empty() ? "(unnamed)" : sample->name.c_str());
		}
	}

	if (force_resample && sample->fx.rate != (uint32_t)SYS_FREQ) {
		if (sample->fx.bits == 8) resample_wav_8(sample.get(), SYS_FREQ);
		else                                resample_wav_16(sample.get(), SYS_FREQ, /*use_cubic=*/true);
	}

	// Assign the id under the same lock as the push_back: ++sound_id outside
	// it can interleave with another load and break the num == index
	// invariant the registry lookups rely on.
	{
		std::scoped_lock lock(audioMutex);
		sample->num = ++sound_id;
		if (sample->name.empty()) {
			sample->name = "sample_" + std::to_string(sample->num);
		}
		lsamples.push_back(sample);
	}
	LOG_INFO("Loaded sample '%s' with ID %d", sample->name.c_str(), sample->num);
	return sample->num;
}

// -----------------------------------------------------------------------------
// load_silent_sample
// Register a silent placeholder sample (from the built-in emptywav data).
//
// Used when a game sample file cannot be found/loaded. Drivers trigger samples
// by hard-coded index into the load order (see sample_start), so a missing
// sample must still occupy its slot -- otherwise every later sample shifts down
// one index and the wrong sounds play. emptywav is 8-bit unsigned silence
// (0x80), which both the voice and software-mixer paths render as true silence.
//
// Returns the new sample ID (>= 0) on success, -1 on failure.
// -----------------------------------------------------------------------------
int load_silent_sample(const char* name)
{
	return load_sample_from_buffer(emptywav, sizeof(emptywav), name, true);
}

// -----------------------------------------------------------------------------
// mixer_upload_sample16
// Replace/initialize a sample's PCM with mono/stereo 16-bit data and format.
// Allocates/reallocates internal storage as needed.
// Returns 0 on success, -1 on failure.
//
// Parameters:
//   samplenum - index into the mixer sample registry (the same value used by sample_start)
//   pcm       - pointer to interleaved 16-bit PCM
//   frames    - number of frames (samples per channel)
//   freq      - sample rate (e.g., 44100)
//   stereo    - false=mono, true=stereo
// -----------------------------------------------------------------------------
int mixer_upload_sample16(int samplenum,
	const int16_t* pcm,
	uint32_t frames,
	int freq,
	bool stereo)
{
	if (!pcm || frames == 0 || freq <= 0) {
		LOG_ERROR("mixer_upload_sample16: invalid args (pcm=%p frames=%u freq=%d)", (void*)pcm, frames, freq);
		return -1;
	}

	std::scoped_lock lock(audioMutex);

	if (samplenum < 0 || samplenum >= static_cast<int>(lsamples.size())) {
		LOG_ERROR("mixer_upload_sample16: invalid samplenum %d", samplenum);
		return -1;
	}

	auto& s = lsamples[samplenum];
	if (!s) return -1;

	// (Re)configure format
	s->fx.format_tag = AAE_WAVE_FORMAT_PCM;
	s->fx.channels = stereo ? 2 : 1;
	s->fx.bits = 16;
	s->fx.rate = freq;
	s->fx.block_align = s->fx.channels * (s->fx.bits / 8);
	s->fx.avg_bytes_sec = s->fx.rate * s->fx.block_align;
	s->fx.cb_size = 0;

	const uint32_t channels = s->fx.channels;
	s->sampleCount = frames * channels;
	s->dataSize = s->sampleCount * sizeof(int16_t);

	// Allocate/resize storage
	s->data8.reset();
	s->data16 = std::make_unique<int16_t[]>(s->sampleCount);

	// Copy PCM
	std::memcpy(s->data16.get(), pcm, s->dataSize);

	s->buffer = s->data16.get();
	s->state = SoundState::Loaded;
	return 0;
}

// -----------------------------------------------------------------------------
// mixer_add_sub_octave
// Bass-reinforce a loaded sample in place: layer an octave-down copy of the
// sample under itself, low-passed to pure sub content. For samples whose
// "low" energy sits above the subwoofer band (llander's thrust rumble is
// centered 60-120 Hz) this puts the same character an octave lower, where a
// sub crossover can pick it up.
//
// The octave-down stretch doubles the loop length, so the sample is rebuilt
// at 2x length - the original tiled twice, the sub layer once - and both
// layers loop seamlessly. Output is always mono 16-bit at the sample's rate.
// Only scales DOWN (never up) when the summed layers would clip, keeping
// ~1.5 dB of headroom.
//
// Parameters:
//   samplenum - sample ID (same index sample_start takes)
//   cutoff_hz - low-pass corner for the sub layer (e.g. 70.0f)
//   gain_db   - sub layer level relative to the original (0 = equal)
//
// Returns 0 on success, -1 on failure.
// -----------------------------------------------------------------------------
int mixer_add_sub_octave(int samplenum, float cutoff_hz, float gain_db)
{
	// Copy the source out as mono 16-bit under the lock, then process
	// unlocked; mixer_upload_sample16 re-locks to swap the PCM back in.
	std::vector<int16_t> mono;
	int rate = 0;
	{
		std::scoped_lock lock(audioMutex);

		if (samplenum < 0 || samplenum >= static_cast<int>(lsamples.size()) ||
			!lsamples[samplenum] || !lsamples[samplenum]->buffer) {
			LOG_ERROR("mixer_add_sub_octave: invalid samplenum %d", samplenum);
			return -1;
		}

		auto& s = lsamples[samplenum];
		const int chn = (s->fx.channels == 2) ? 2 : 1;
		const uint32_t frames = s->sampleCount / chn;
		if (frames == 0) {
			LOG_ERROR("mixer_add_sub_octave: sample %d is empty", samplenum);
			return -1;
		}
		rate = static_cast<int>(s->fx.rate);

		mono.resize(frames);
		if (s->fx.bits == 8 && s->data8) {
			const uint8_t* d = s->data8.get();
			for (uint32_t i = 0; i < frames; i++) {
				int acc = 0;
				for (int c = 0; c < chn; c++) acc += Make16bit(d[i * chn + c]);
				mono[i] = static_cast<int16_t>(acc / chn);
			}
		}
		else if (s->data16) {
			const int16_t* d = s->data16.get();
			for (uint32_t i = 0; i < frames; i++) {
				int acc = 0;
				for (int c = 0; c < chn; c++) acc += d[i * chn + c];
				mono[i] = static_cast<int16_t>(acc / chn);
			}
		}
		else {
			LOG_ERROR("mixer_add_sub_octave: sample %d has no PCM", samplenum);
			return -1;
		}
	}
	if (rate <= 0) return -1;

	const uint32_t n = static_cast<uint32_t>(mono.size());

	// Octave down = stretch to 2x length at the same rate.
	std::vector<int16_t> sub(static_cast<size_t>(n) * 2);
	cubic_interpolation_16_into(mono.data(), static_cast<int32_t>(n),
		sub.data(), static_cast<int32_t>(sub.size()));

	// Keep only true sub content; two passes for a steeper skirt.
	biquad_lowpass_inplace_i16(sub.data(), static_cast<int>(sub.size()),
		static_cast<float>(rate), cutoff_hz, 0.707f, 2);

	// Original tiled twice + sub layer once.
	const double g = dBToAmplitude(gain_db);
	std::vector<double> mix(sub.size());
	double peak = 0.0;
	for (size_t i = 0; i < mix.size(); i++) {
		mix[i] = static_cast<double>(mono[i % n]) + g * sub[i];
		peak = (std::max)(peak, std::fabs(mix[i]));
	}

	// Normalize only if the sum would eat the headroom.
	const double target = 32767.0 * dBToAmplitude(-1.5);
	const double scale = (peak > target) ? target / peak : 1.0;

	std::vector<int16_t> out(mix.size());
	for (size_t i = 0; i < out.size(); i++)
		out[i] = static_cast<int16_t>(std::lround(mix[i] * scale));

	LOG_INFO("mixer_add_sub_octave: sample %d reinforced (cutoff %.0f Hz, gain %+.1f dB, scale %.2f)",
		samplenum, cutoff_hz, gain_db, scale);

	return mixer_upload_sample16(samplenum, out.data(),
		static_cast<uint32_t>(out.size()), rate, false);
}

// -----------------------------------------------------------------------------
// mixer_init
// Initializes the mixer with an integer frames-per-second clock and starts the
// audio worker thread. Audio generation is frame-locked: one call to
// mixer_update() per emulation/video frame produces and submits that frame's
// audio.
//
// Parameters:
//   rate - output sample rate in Hz (e.g., 44100 or 48000)
//   fps  - emulation/video frame rate (integer)
//
// Behavior:
//   - BUFFER_SIZE = rate / fps is the nominal (truncated) per-frame length.
//     When rate % fps != 0 the mix loop adds one extra sample on some frames
//     via the g_spf_* remainder accumulator, so the long-term average is
//     exactly  rate  with zero drift.
//   - The XAudio2 backend allocates one frame of headroom for those N+1
//     frames.
// -----------------------------------------------------------------------------
int mixer_init(int rate, int fps)  // <<< integer FPS
{
	// FIX: Ensure any previous instance is fully shut down
	if (audioThreadActive.load(std::memory_order_acquire)) {
		LOG_ERROR("mixer_init: mixer already active, call mixer_end() first");
		return 0;
	}
	
	// Validate inputs.
	if (rate <= 0 || fps <= 0) {
		LOG_ERROR("mixer_init: invalid args (rate=%d fps=%d)", rate, fps);
		return 0;
	}

	// Nominal buffer size for each frame/update; the truncation remainder is
	// paid back N/N+1 style in mixer_update_internal (see g_spf_* above).
	BUFFER_SIZE = rate / fps;
	g_spf_rem = rate % fps;
	g_spf_fps = fps;
	g_spf_accum = 0;
	SYS_FREQ = rate;

	if (BUFFER_SIZE <= 0) {
		LOG_ERROR("mixer_init: invalid BUFFER_SIZE=%d (rate=%d fps=%d)", BUFFER_SIZE, rate, fps);
		return 0;
	}

	LOG_INFO("Mixer init, BUFFER SIZE = %d, freq %d framerate %d", BUFFER_SIZE, rate, fps);

	// Stand up the streaming backend for whichever platform this is - XAudio2
	// on Windows, ALSA on Linux. This file never names a concrete backend;
	// create_audio_backend() (audio_backend.h) is defined once per platform.
	// The voice path routes through g_backend's Voice* methods, so no separate
	// engine handle is needed either.
	auto backend = create_audio_backend();
	if (!backend) {
		// No sound card is a legitimate configuration, not an error - run silent.
		LOG_ERROR("mixer_init: no audio backend available for this platform");
		return 0;
	}
	if (!backend->Init(rate, fps)) {
		LOG_ERROR("mixer_init: backend Init failed");
		return 0; // unique_ptr destructor calls Shutdown
	}

	// Follow the DEVICE's rate, not the requested one. The ALSA backend asks
	// the device what it natively runs (see set_rate_resample there) and may
	// come back with e.g. 48000 for a 44100 request. Every derived quantity
	// must then be recomputed from the granted rate - leaving BUFFER_SIZE and
	// SYS_FREQ at the requested rate would make the mixer synthesize one
	// frame's worth of 44100 while the device consumes one frame's worth of
	// 48000: pitch shift plus starvation. XAudio2 echoes the request back, so
	// this is a no-op on Windows.
	//
	// Callers that size their own buffers from the rate must re-read it AFTER
	// mixer_init via mixer_get_output_rate() - aae_emulator.cpp writes it back
	// to config.samplerate for the sound cores, which init later (Step 14).
	{
		const int granted = backend->OutputRate();
		if (granted > 0 && granted != rate) {
			LOG_INFO("mixer_init: backend granted %d Hz (requested %d) - refitting",
			         granted, rate);
			rate        = granted;
			BUFFER_SIZE = rate / fps;
			g_spf_rem   = rate % fps;
			g_spf_accum = 0;
			SYS_FREQ    = rate;
			if (BUFFER_SIZE <= 0) {
				LOG_ERROR("mixer_init: invalid BUFFER_SIZE=%d after rate refit (rate=%d fps=%d)",
				          BUFFER_SIZE, rate, fps);
				return 0;
			}
		}
	}
	// The backend decided hdmi_passthrough during Init; the chip widener follows.
	g_chipWidth.configure(backend->HdmiStereoActive(), rate);
	g_backend = std::move(backend);

	// A new session always starts unpaused. This must precede the master
	// push below: mixer_set_master_volume defers the backend write while
	// paused, and the previous game may have been quit from the pause menu.
	sound_paused = false;

	g_driver_sample_vol = 255;

	// Apply the canonical 80% default through the squared taper so g_master_pct
	// and the actual XAudio2 gain agree from the start.
	mixer_set_master_volume(80);

	// Bring up positional audio for the voice path. Failure is non-fatal -
	// streaming + non-positional voices still work; sample_set_world_position
	// will just be a logged no-op.
	g_3d_inited = audio_3d_init(g_backend->OutputChannelMask(),
		g_backend->OutputChannelCount());

	// Reset channel state.
	for (int i = 0; i < MAX_CHANNELS; ++i) {
		channel[i] = CHANNEL();
	}

	// FIX: Reset ALL thread state flags BEFORE starting the thread
	audioThreadExit.store(false, std::memory_order_release);
	audioThreadRun.store(false, std::memory_order_release);
	queuedFrames.store(0, std::memory_order_release);
	lastSignalTime = std::chrono::steady_clock::now();

	try {
		audioThread = std::thread(audio_thread_func);
		// Mark mixer as active after thread starts successfully.
		audioThreadActive.store(true, std::memory_order_release);
	}
	catch (const std::exception& e) {
		LOG_ERROR("mixer_init: failed to start audio thread: %s", e.what());
		audio_3d_shutdown();
		g_3d_inited = false;
		g_backend.reset();
		return 0;
	}
	catch (...) {
		LOG_ERROR("mixer_init: failed to start audio thread (unknown exception)");
		audio_3d_shutdown();
		g_3d_inited = false;
		g_backend.reset();
		return 0;
	}

	return 1;
}

// -----------------------------------------------------------------------------
// mixer_get_output_rate
// The negotiated rate the mixer actually runs at - see mixer.h. SYS_FREQ is
// only meaningful once mixer_init has succeeded, so report 0 until then.
// -----------------------------------------------------------------------------
int mixer_get_output_rate(void)
{
	return audioThreadActive.load(std::memory_order_acquire) ? SYS_FREQ : 0;
}

// -----------------------------------------------------------------------------
// Speaker request - see mixer.h. Plain int, set once before mixer_init on the
// game thread and read once inside backend Init on the same call chain.
// -----------------------------------------------------------------------------
static int g_speaker_config  = 0;
static int g_surround_encode = 1;

// [main] hdmi_passthrough: -1 auto, 0 off, 1 on. Set before mixer_init; the
// Linux backend resolves it once at Init (see mixer.h).
static int g_hdmi_passthrough = -1;

void mixer_set_hdmi_passthrough(int mode)
{
	g_hdmi_passthrough = (mode == 0 || mode == 1) ? mode : -1;
}

int mixer_get_hdmi_passthrough(void)
{
	return g_hdmi_passthrough;
}

static int g_audio_output = 0;

void mixer_set_audio_output(int mode)
{
	g_audio_output = (mode >= 1 && mode <= 3) ? mode : 0;
}

int mixer_get_audio_output(void)
{
	return g_audio_output;
}

static std::atomic<int> g_output_filter{ 1 };

void mixer_set_output_filter(int preset)
{
	g_output_filter.store((preset >= 0 && preset <= 2) ? preset : 1, std::memory_order_relaxed);
}

int mixer_get_output_filter(void)
{
	return g_output_filter.load(std::memory_order_relaxed);
}

const char* mixer_get_output_mode_description(void)
{
	return g_backend ? g_backend->OutputModeDescription() : "";
}

void mixer_set_speaker_config(int channels)
{
	g_speaker_config = (channels == 6 || channels == 2) ? channels : 0;
}

int mixer_get_speaker_config(void)
{
	return g_speaker_config;
}

void mixer_set_surround_encode(int enabled)
{
	g_surround_encode = enabled ? 1 : 0;
}

int mixer_get_surround_encode(void)
{
	return g_surround_encode;
}

// -----------------------------------------------------------------------------
// mixer_soft_clip
// Soft-knee output saturation. Below the knee (-1.16 dBFS) the mix passes
// through BIT-EXACT; only genuine overmix -- summed channels exceeding the
// knee -- is folded smoothly (tanh, C1-continuous at the knee) into the
// remaining headroom, approaching but never reaching digital full scale.
// Replaces the old always-on tanh, which compressed EVERY sample: full-scale
// legal audio lost ~2.4 dB (tanh(1.0) = 0.762) and picked up harmonic
// distortion even when nothing was clipping.
// -----------------------------------------------------------------------------
static inline int16_t mixer_soft_clip(int32_t v)
{
	constexpr int32_t kKnee = 28672;    // 0.875 * 32768: start of the saturation region
	constexpr float   kFold = 4096.0f;  // 32768 - kKnee: headroom the overshoot folds into
	if (v >= -kKnee && v <= kKnee)
		return static_cast<int16_t>(v);
	const float over = static_cast<float>(std::abs(v) - kKnee) / kFold;
	const float y = static_cast<float>(kKnee) + kFold * std::tanh(over);
	// float tanh() returns exactly 1.0f for over > ~9 (extreme overmix),
	// making y = 32768.0 - clamp so the int16 cast can't wrap to -32768.
	int32_t q = static_cast<int32_t>(y);
	if (q > 32767) q = 32767;
	return static_cast<int16_t>(v < 0 ? -q : q);
}

// -----------------------------------------------------------------------------
// mixer_update_internal
// Software mix to an interleaved 16-bit stereo ring buffer for XAudio2.
// - Runs once per emulation/video frame (frame-locked).
// - Mixes N or N+1 samples per frame via the g_spf_* remainder accumulator,
//   so non-divisible rate/fps pairs (44100/57) don't drift.
// - Mono sources: pan is IGNORED (centered). We duplicate to L/R pre-pan.
// - Stereo sources: pan is applied as a post-balance using equal-power gains.
//
// Notes:
//   - Uses per-call variable length: xaudio2_update(soundbuffer, frames*4).
//   - Scratch accumulators auto-grow to the largest frame seen (no shrink),
//     avoiding reallocs on alternating N / N+1 frames.
// -----------------------------------------------------------------------------
static void mixer_update_internal()
{
	if (!g_backend) return;

	uint8_t* soundbuffer = g_backend->GetNextBuffer();
	int16_t* out = reinterpret_cast<int16_t*>(soundbuffer);

	std::scoped_lock lock(audioMutex);

	// One mix pass consumes one queued stream frame per stream channel.
	for (int chan : audio_list) stream_dequeue_locked(chan);

	// N or N+1 samples this frame: BUFFER_SIZE is the truncated base, and the
	// remainder accumulator adds the extra sample whenever a whole one is
	// owed, so long-term output exactly matches the sample rate.
	int samplesThisFrame = BUFFER_SIZE;
	if (g_spf_rem > 0) {
		g_spf_accum += g_spf_rem;
		if (g_spf_accum >= g_spf_fps) {
			g_spf_accum -= g_spf_fps;
			++samplesThisFrame;
		}
	}
	if (samplesThisFrame <= 0) {
		g_backend->Submit(soundbuffer, 0);
		return;
	}

	// ----- one-time scratch buffers for the per-sample accumulators (no per-call alloc) -----
	static std::unique_ptr<int32_t[]> accumL;
	static std::unique_ptr<int32_t[]> accumR;
	static int scratchSize = 0;
	if (samplesThisFrame > scratchSize) {
		accumL.reset(new int32_t[samplesThisFrame]);
		accumR.reset(new int32_t[samplesThisFrame]);
		scratchSize = samplesThisFrame;
	}

	// ---- mix and track peaks in the same pass ----
	int32_t peakL = 0; // max |L|
	int32_t peakR = 0; // max |R|

	const bool widen = g_chipWidth.enabled();

	for (int i = 0; i < samplesThisFrame; ++i)
	{
		int32_t fmixL = 0;
		int32_t fmixR = 0;
		int32_t mono = 0;

		if (!sound_paused)
		{
			for (auto it = audio_list.begin(); it != audio_list.end(); )
			{
				int chan = *it;
				auto& ch = channel[chan];

				// Sample lifetime is pinned by CHANNEL::playing_sample (shared_ptr).
				// If the channel was started without a sample, drop it.
				auto& sample = ch.playing_sample;
				if (!sample) {
					it = audio_list.erase(it);
					continue;
				}

				const int chCount   = sample->fx.channels;       // 1 or 2
				const int bits      = sample->fx.bits;  // 8 or 16
				const uint32_t totalFrames = sample->sampleCount / static_cast<uint32_t>((std::max)(1, chCount));
				if (totalFrames == 0) { ++it; continue; }

				// End-of-sample / loop-wrap handling at frame granularity.
				// step_q32 == (1<<32) is the native-rate fast path; non-unity step means
				// the channel is doing inline resampling (e.g. 96k chip -> 44.1k system).
				uint32_t idx = static_cast<uint32_t>(ch.pos_q32 >> 32);
				const bool isStream = (ch.stream_type == static_cast<int>(SoundState::Stream));
				// A stream buffer is one frame of audio, floor(rate / fps) long.
				// On a frame that mixes N+1 samples (rate % fps != 0: 44100/40,
				// 48000/57...) or when the declared native rate runs a little
				// ahead of what is pushed, the read reaches the end of the buffer
				// before the frame is done. Wrapping there replays sample 0 of the
				// same frame - one stale sample, an audible tick, many times a
				// second. Hold the last sample instead and leave the position
				// where it is, so the next frame starts at its own first sample
				// (stream_reanchor_locked keeps only the sub-sample remainder).
				// Only for a buffer dequeued this pass: with no new frame the
				// channel keeps looping its current buffer, as before.
				bool hold = false;
				if (idx >= totalFrames && isStream && g_streamQ[chan].fresh) {
					hold = true;
					idx = totalFrames - 1;
				}
				if (idx >= totalFrames) {
					if (!ch.looping) {
						// Data can run out while a release fade is mid-walk
						// (released near the sample's end); the armed step
						// must not survive into this channel's next use.
						fade_step[chan] = 0.0;
						ch.vol = channel_gain(ch);
						ch.state = SoundState::Stopped;
						ch.isPlaying = false;
						ch.playing_sample.reset();
						it = audio_list.erase(it);
						continue;
					}
					// Wrap: keep fractional remainder, subtract one buffer's worth.
					ch.pos_q32 -= static_cast<uint64_t>(totalFrames) << 32;
					idx = static_cast<uint32_t>(ch.pos_q32 >> 32);
					if (idx >= totalFrames) {
						// Defensive: only triggers if step_q32 is absurdly large.
						ch.pos_q32 = 0;
						idx = 0;
					}
				}

				// Pick the second interp endpoint. For streams the buffer is overwritten
				// every frame by stream_update, so the natural continuation across the
				// buffer boundary (idx == totalFrames - 1) lives in a buffer we don't have
				// yet -- sample-and-hold avoids click without needing 1-frame lookahead.
				// For looping WAV samples the seam IS the loop point, so wrap to frame 0.
				uint32_t nidx;
				if (idx + 1 < totalFrames)        nidx = idx + 1;
				else if (isStream)                nidx = idx;
				else if (ch.looping)              nidx = 0;
				else                              nidx = idx;

				const int32_t frac_q15 = hold ? 0 : static_cast<int32_t>((ch.pos_q32 >> 17) & 0x7FFF);

				// Read the two frames that bracket the fractional position.
				int32_t aL = 0, aR = 0, bL = 0, bR = 0;
				if (bits == 16 && sample->data16) {
					const int16_t* d = sample->data16.get();
					if (chCount == 2) {
						aL = d[idx  * 2 + 0];
						aR = d[idx  * 2 + 1];
						bL = d[nidx * 2 + 0];
						bR = d[nidx * 2 + 1];
					} else {
						aL = aR = d[idx];
						bL = bR = d[nidx];
					}
				}
				else if (bits == 8 && sample->data8) {
					const uint8_t* d = sample->data8.get();
					if (chCount == 2) {
						aL = (static_cast<int32_t>(d[idx  * 2 + 0]) - 128) << 8;
						aR = (static_cast<int32_t>(d[idx  * 2 + 1]) - 128) << 8;
						bL = (static_cast<int32_t>(d[nidx * 2 + 0]) - 128) << 8;
						bR = (static_cast<int32_t>(d[nidx * 2 + 1]) - 128) << 8;
					} else {
						aL = aR = (static_cast<int32_t>(d[idx])  - 128) << 8;
						bL = bR = (static_cast<int32_t>(d[nidx]) - 128) << 8;
					}
				}

				// Linear interpolation in Q15. Provably in int16 range, no saturate needed.
				// When step_q32 == 1<<32, frac_q15 is always 0 and this collapses to sL=aL.
				const int32_t sL = aL + (((bL - aL) * frac_q15) >> 15);
				const int32_t sR = aR + (((bR - aR) * frac_q15) >> 15);

				const float vol = static_cast<float>(ch.vol);
				float gL = 1.0f, gR = 1.0f;
				if (chCount == 2) {
					mixer_pan_gains(ch.pan, gL, gR);
				}

				const int32_t left = static_cast<int32_t>(sL * vol * gL);
				fmixL += left;
				// Only mono sources feed the HDMI widener; genuine stereo
				// samples are never processed.
				if (chCount == 1 && widen) mono += left;
				fmixR += static_cast<int32_t>(sR * vol * gR);

				// Release fade (sample_end_mixer): one gain step per output
				// sample, and the channel ends the moment it reaches zero -
				// the same stop the end-of-data path above performs, but at
				// guaranteed-silent level.
				if (fade_step[chan] > 0.0) {
					ch.vol -= fade_step[chan];
					if (ch.vol <= 0.0) {
						ch.vol = 0.0;
						fade_step[chan] = 0.0;
						ch.state = SoundState::Stopped;
						ch.isPlaying = false;
						ch.playing_sample.reset();
						it = audio_list.erase(it);
						continue;
					}
				}

				if (!hold) ch.pos_q32 += ch.step_q32;
				++it;
			}
		}

		if (widen) {
			int dl, dr;
			g_chipWidth.process(mono, dl, dr);
			if (!sound_paused) { fmixL += dl; fmixR += dr; }
		}

		accumL[i] = fmixL;
		accumR[i] = fmixR;

		// Track peaks on-the-fly
		const int32_t a = std::abs(fmixL);
		const int32_t b = std::abs(fmixR);
		if (a > peakL) peakL = a;
		if (b > peakR) peakR = b;
	}

#ifdef USE_VUMETER
	// ---- VU calculation  ----
	constexpr float kInvFullScale = 1.0f / 32767.0f;
	constexpr float kDecay = 0.94f;
	float curL = std::min(1.0f, peakL * kInvFullScale);
	float curR = std::min(1.0f, peakR * kInvFullScale);

	float prevL = g_vuL.load(std::memory_order_relaxed);
	float prevR = g_vuR.load(std::memory_order_relaxed);
	g_vuL.store(vu_decay_step(prevL, curL, kDecay), std::memory_order_relaxed);
	g_vuR.store(vu_decay_step(prevR, curR, kDecay), std::memory_order_relaxed);
#endif

	// ---- write out with soft-knee saturation (see mixer_soft_clip) ----
	// Per-sample, so a loud transient saturates only itself instead of
	// pumping the whole frame's volume down.
	for (int i = 0; i < samplesThisFrame; ++i) {
		out[2 * i + 0] = mixer_soft_clip(accumL[i]);
		out[2 * i + 1] = mixer_soft_clip(accumR[i]);
	}
		
	// Submit variable-length frame (stereo 16-bit = 4 bytes per frame)
	g_backend->Submit(soundbuffer, static_cast<uint32_t>(samplesThisFrame * 4));
}

// -----------------------------------------------------------------------------
// mixer_reap_voice_channels
// Walks the voice-path channels and releases any whose XAudio2 buffers have
// drained. The voice object itself is kept (cheap to reuse on the next
// sample_start) but the SAMPLE reference is released so that, if the registry
// slot was nulled by sample_remove, the PCM memory is freed promptly.
//
// Also refreshes the X3DAudio output matrix for any channel marked positional,
// so the spatial placement tracks listener and source motion automatically.
//
// Called once per frame from mixer_update.
// -----------------------------------------------------------------------------
static void mixer_reap_voice_channels()
{
	std::scoped_lock lock(audioMutex);
	for (int i = 0; i < MAX_CHANNELS; ++i) {
		auto& ch = channel[i];
		if (!ch.voice || !ch.playing_sample) continue;

		if (g_backend->VoiceBuffersQueued(ch.voice) == 0) {
			ch.isPlaying = false;
			ch.state = SoundState::Stopped;
			ch.is_positional = false;       // sample is done; positional state goes with it
			ch.playing_sample.reset();
			continue;
		}

		// Still playing - refresh positional matrix if applicable.
		if (ch.is_positional && g_3d_inited) {
			audio_3d_apply_2d(ch.voice,
				ch.world_x, ch.world_y, ch.playing_sample->fx.channels);
		}
	}
}

// -----------------------------------------------------------------------------
// mixer_update
// Reaps any drained voice-path channels (so removed SAMPLEs can be freed),
// then signals the audio thread to run mixer_update_internal().
// -----------------------------------------------------------------------------
void mixer_update()
{
	// FIX: Only signal if mixer is active
	if (!audioThreadActive.load(std::memory_order_acquire)) {
		return;
	}

	mixer_reap_voice_channels();

	{
		std::scoped_lock lock(audioMutex);
		stream_seal_frames_locked();
	}

	{
		std::lock_guard<std::mutex> lock(audioCVMutex);
		// Count and run flag change together under the lock the audio thread
		// claims them under. Incrementing outside it let the thread take the
		// count early, then wake on the flag with nothing pending and mix a
		// frame that was never signalled (an occasional duplicate frame).
		queuedFrames++;
		lastSignalTime = std::chrono::steady_clock::now(); // read by audio thread under the same lock
		audioThreadRun.store(true, std::memory_order_release);
	}
	audioCV.notify_one();
}

// -----------------------------------------------------------------------------
// mixer_wavwrite_start / mixer_wavwrite_stop
// -wavwrite session capture, forwarded to the backend (see audio_backend.h).
// -----------------------------------------------------------------------------
bool mixer_wavwrite_start(const char* path)
{
	if (!g_backend) {
		LOG_ERROR("mixer_wavwrite_start: no audio backend - cannot record");
		return false;
	}
	return g_backend->CaptureStart(path);
}

void mixer_wavwrite_stop(void)
{
	if (g_backend) g_backend->CaptureStop();
}

void mixer_end()
{
	// FIX: Check if mixer is even active
	if (!audioThreadActive.load(std::memory_order_acquire)) {
		LOG_INFO("mixer_end: mixer not active, nothing to do");
		return;
	}
	
	LOG_INFO("mixer_end: shutting down audio thread...");
	
	// FIX: Signal the thread to exit
	{
		std::lock_guard<std::mutex> lock(audioCVMutex);
		audioThreadExit.store(true, std::memory_order_release);
	}
	audioCV.notify_one();
	
	// FIX: Wait for thread to actually finish
	if (audioThread.joinable()) {
		audioThread.join();
	}
	
	// FIX: Mark mixer as inactive AFTER thread has joined
	audioThreadActive.store(false, std::memory_order_release);
	
	LOG_INFO("mixer_end: audio thread stopped, cleaning up resources...");

	// Finalize any -wavwrite capture before voices/backend are torn down.
	if (g_backend) g_backend->CaptureStop();

	// Tear down positional first so any matrix work in flight stops touching
	// voices we're about to destroy.
	audio_3d_shutdown();
	g_3d_inited = false;

	// Stop all channels under the mutex BEFORE destroying the backend. When
	// the IXAudio2 engine goes away every IXAudio2SourceVoice* it owns becomes
	// invalid; if we left them parked in CHANNEL::voice, every subsequent
	// sample_set_volume / sample_set_pan / sample_set_freq / sample_playing
	// call (between mixer_end and the next mixer_init) would deref freed
	// memory. stop_channel_locked destroys each voice cleanly, clears
	// ch.voice and ch.playing_sample, and removes the channel from
	// audio_list -- leaving the channel array in the same default-constructed
	// state that mixer_init expects.
	{
		std::scoped_lock lock(audioMutex);
		for (int i = 0; i < MAX_CHANNELS; ++i) {
			stop_channel_locked(i);
			g_streamQ[i] = StreamQueue{};
		}
		audio_list.clear();
		for (auto& sample : lsamples) {
			if (sample && sample->buffer)
				LOG_INFO("Freeing sample #%d named %s", sample->num, sample->name.c_str());
		}
		lsamples.clear();
	}

	// Tear down the backend. All channels were already stopped above (which
	// destroyed their voices through g_backend), so nothing races reset() here.
	g_backend.reset();

	// Reset sound_id so new samples start fresh on next init.
	sound_id = -1;
	
	LOG_INFO("mixer_end: complete");
}

// -----------------------------------------------------------------------------
// stop_channel_locked
// Path-agnostic full stop of a single channel. Caller must already hold
// audioMutex and have validated chanid in [0, MAX_CHANNELS).
//
// Destroys any XAudio2 voice on the channel, evicts the channel from the
// software-mixer audio_list, resets all playback/position/rate/positional
// bookkeeping, and releases the SAMPLE reference so sample_remove can free
// memory. Used by sample_stop, sample_stop_mixer, stream_stop, and
// samples_stop_all -- they all want the same cleanup regardless of which
// start API the channel was originally launched with.
// -----------------------------------------------------------------------------
static void stop_channel_locked(int chanid)
{
	auto& ch = channel[chanid];

	if (ch.voice) {
		g_backend->VoiceStop(ch.voice);
		g_backend->VoiceFlush(ch.voice);
		g_backend->VoiceDestroy(ch.voice);
		ch.voice = nullptr;
	}
	audio_list.remove(chanid);

	// A release fade may have walked ch.vol partway down; ch.volume is the
	// source of truth, so re-sync the applied gain and disarm the fade.
	fade_step[chanid] = 0.0;
	ch.vol = channel_gain(ch);
	g_streamAA[chanid].disable();

	ch.state             = SoundState::Stopped;
	ch.isPlaying         = false;
	ch.looping           = 0;
	ch.pos_q32           = 0;
	ch.step_q32          = (1ull << 32);
	ch.stream_type       = 0;
	ch.is_positional     = false;
	ch.world_x = ch.world_y = 0.0f;
	ch.loaded_sample_num = -1;
	ch.playing_sample.reset();
}

void sample_stop(int chanid)
{
	if (chanid < 0 || chanid >= MAX_CHANNELS) {
		LOG_ERROR("sample_stop: invalid channel %d", chanid);
		return;
	}
	std::scoped_lock lock(audioMutex);
	stop_channel_locked(chanid);
}

// -----------------------------------------------------------------------------
// SetPan
// Applies panning/balance on a source voice's output matrix.
//
// Builds a srcCh x dstCh matrix where dstCh is the master's actual channel
// count (possibly surround). Audio is routed to the front L/R only; surround
// channels stay silent for non-positional voices. Positional voices skip this
// path entirely and use X3DAudio's matrix via audio_3d_apply_2d.
//
// Behavior:
//   - Mono source: pan is ignored; output is centered (L=R=1.0, others 0).
//   - Stereo source: equal-power balance to front L / front R.
// -----------------------------------------------------------------------------
static void SetPan(VoiceHandle* voice, int panByte)
{
	if (!voice || !g_backend) return;

	const uint32_t srcCh = g_backend->VoiceInputChannels(voice);
	const uint32_t dstCh = g_backend->OutputChannelCount();
	if (dstCh == 0 || srcCh == 0) return;

	// XAudio2 SetOutputMatrix layout (per official docs): the level sent from
	// source channel S to destination channel D lives at
	//   pLevelMatrix[SourceChannels * D + S]
	// i.e. the matrix is laid out destination-major (one row per destination
	// channel, columns are source channels). This is the OPPOSITE of what the
	// "row-major rows=source" reading would suggest; getting it wrong puts
	// stereo R onto the LFE channel and produces silence with no error.
	std::vector<float> m(srcCh * dstCh, 0.0f);

	if (srcCh == 1) {
		// Mono -> front L + front R (center, pan ignored).
		// For srcCh=1 the formula collapses to m[D], so this works regardless
		// of which interpretation you assumed.
		m[srcCh * 0 + 0] = 1.0f;                  // src 0 -> dst 0 (FL)
		if (dstCh >= 2) m[srcCh * 1 + 0] = 1.0f;  // src 0 -> dst 1 (FR)
	}
	else if (srcCh == 2) {
		// Stereo balance to front L / front R using equal-power gains.
		float gL = 1.0f, gR = 1.0f;
		mixer_pan_gains(panByte, gL, gR);
		if (dstCh == 1) {
			// Fold both sides to a mono endpoint, preserving the pan balance.
			m[0] = gL * 0.70710678f;
			m[1] = gR * 0.70710678f;
		} else {
			m[0] = gL;          // src L -> FL
			m[srcCh + 1] = gR;  // src R -> FR
		}
	}
	else {
		// Unusual source layout: identity over min(src, dst), rest silent.
		const uint32_t minCh = (srcCh < dstCh) ? srcCh : dstCh;
		for (uint32_t c = 0; c < minCh; ++c) {
			m[srcCh * c + c] = 1.0f;
		}
	}

	g_backend->VoiceSetOutputMatrix(voice, srcCh, dstCh, m.data());
}

// -----------------------------------------------------------------------------
// sample_remove
// Removes a sample from the registry. The slot is nulled, NOT erased, so the
// num == index invariant that the rest of the code relies on is preserved.
// If any channel is still playing this sample, its CHANNEL::playing_sample
// shared_ptr keeps the SAMPLE memory alive until the channel stops. The audio
// thread reads through ch.playing_sample (not the registry), so playback in
// progress continues uninterrupted.
// -----------------------------------------------------------------------------
void sample_remove(int samplenum)
{
	std::scoped_lock lock(audioMutex);

	if (samplenum < 0 || samplenum >= static_cast<int>(lsamples.size())) {
		LOG_ERROR("sample_remove: invalid samplenum %d", samplenum);
		return;
	}
	auto& slot = lsamples[samplenum];
	if (!slot) return; // already removed

	const long uses = slot.use_count();
	LOG_INFO("sample_remove: dropping sample #%d '%s' (registry ref count was %ld; channels still playing keep their reference)",
		samplenum, slot->name.c_str(), uses);

	slot.reset(); // null the slot; channels with playing_sample stay valid
}

// -----------------------------------------------------------------------------
// sample_get_position
// Returns playback position in FRAMES (per-channel sample ticks), not bytes
// and not interleaved sample elements. 0 if the channel has no active sample.
// -----------------------------------------------------------------------------
int sample_get_position(int chanid)
{
	if (chanid < 0 || chanid >= MAX_CHANNELS) return 0;
	std::scoped_lock lock(audioMutex);

	auto& ch = channel[chanid];
	if (!ch.playing_sample) return 0;

	return static_cast<int>(ch.pos_q32 >> 32);
}

// -----------------------------------------------------------------------------
// sample_set_volume / sample_get_volume         (0..255, legacy)
// sample_set_volume_percent / sample_get_volume_percent  (0..100)
//
// Both APIs set the channel's own level, which is LINEAR (gain = vol/255,
// VolumeByteToLinear in mixer.h); the user's group/master levels use the squared
// taper (VolumeNormalizedToLinear) and multiply on top. The stored byte
// (ch.volume) is the source of truth; ch.vol holds the
// derived linear gain used by both the XAudio2 voice path (SetVolume) and the
// software-mixer per-sample multiply.
// -----------------------------------------------------------------------------
void sample_set_volume(int chanid, int volume)
{
	if (chanid < 0 || chanid >= MAX_CHANNELS) {
		LOG_ERROR("sample_set_volume: invalid channel %d", chanid);
		return;
	}

	std::scoped_lock lock(audioMutex);

	auto& ch = channel[chanid];
	volume = std::clamp(volume, 0, 255);
	ch.volume = volume;

	const float gain = channel_gain(ch);
	ch.vol = static_cast<double>(gain);

	if (ch.voice) {
		g_backend->VoiceSetVolume(ch.voice, gain);
	}
}

int sample_get_volume(int chanid)
{
	if (chanid < 0 || chanid >= MAX_CHANNELS) return 0;
	std::scoped_lock lock(audioMutex);
	return std::clamp(channel[chanid].volume, 0, 255);
}

void sample_set_volume_percent(int chanid, int pct)
{
	sample_set_volume(chanid, VolPercentToByte(pct));
}

int sample_get_volume_percent(int chanid)
{
	return VolByteToPercent(sample_get_volume(chanid));
}

// -----------------------------------------------------------------------------
// sample_set_position
// Seek a channel to pos_frames. Software-mixer path: clamped to sample length
// and written into pos_q32 (the 32.32 fixed-point position used by the mix loop).
// Voice path: XAudio2 has no SetPosition; seeking requires Stop+FlushSourceBuffers
// +resubmit-with-PlayBegin which we don't do today, so the voice path is a logged
// no-op. Tell me if you need it.
// -----------------------------------------------------------------------------
void sample_set_position(int chanid, int pos_frames)
{
	if (chanid < 0 || chanid >= MAX_CHANNELS) {
		LOG_ERROR("sample_set_position: invalid channel %d", chanid);
		return;
	}
	std::scoped_lock lock(audioMutex);

	auto& ch = channel[chanid];

	if (ch.voice) {
		LOG_ERROR("sample_set_position: channel %d is on the voice path; seek not implemented", chanid);
		return;
	}
	if (!ch.playing_sample) {
		LOG_ERROR("sample_set_position: channel %d has no active sample", chanid);
		return;
	}

	const int nch = std::max<int>(1, ch.playing_sample->fx.channels);
	const uint32_t total_frames = ch.playing_sample->sampleCount / static_cast<uint32_t>(nch);
	if (pos_frames < 0) pos_frames = 0;
	if (static_cast<uint32_t>(pos_frames) >= total_frames) pos_frames = static_cast<int>(total_frames > 0 ? total_frames - 1 : 0);

	ch.pos_q32 = static_cast<uint64_t>(pos_frames) << 32;
}

int sample_get_freq(int chanid)
{
	if (chanid < 0 || chanid >= MAX_CHANNELS) return 0;
	std::scoped_lock lock(audioMutex);
	auto& ch = channel[chanid];
	// Read native rate from the SAMPLE so the answer is correct on both the
	// voice path (where ch.frequency mirrors this at start time) and the
	// mixer/stream path (where ch.frequency is never set). Returns the BASE
	// rate, not the currently-applied playback rate -- see header note.
	if (!ch.playing_sample) return 0;
	return static_cast<int>(ch.playing_sample->fx.rate);
}

void sample_set_freq(int chanid, int freq)
{
	if (chanid < 0 || chanid >= MAX_CHANNELS || freq <= 0) return;
	std::scoped_lock lock(audioMutex);
	auto& ch = channel[chanid];
	if (ch.voice) {
		if (ch.frequency > 0) {
			float ratio = static_cast<float>(freq) / static_cast<float>(ch.frequency);
			g_backend->VoiceSetFrequencyRatio(ch.voice, ratio);
		}
	} else if (SYS_FREQ > 0) {
		// Mixer path: step is "source frames per output frame". Setting freq = F
		// means "consume F source frames per second of output", so the mix loop
		// resamples F -> SYS_FREQ inline.
		ch.step_q32 = (static_cast<uint64_t>(freq) << 32) / static_cast<uint64_t>(SYS_FREQ);
	}
}

void sample_set_pan(int chanid, int pan)
{
	if (chanid < 0 || chanid >= MAX_CHANNELS) {
		LOG_ERROR("sample_set_pan: invalid channel %d", chanid);
		return;
	}
	std::scoped_lock lock(audioMutex);
	auto& ch = channel[chanid];
	ch.pan = std::clamp(pan, 0, 255);
	if (ch.voice) {
		SetPan(ch.voice, ch.pan);
	}
}

int sample_get_pan(int chanid)
{
	if (chanid < 0 || chanid >= MAX_CHANNELS) return 128;
	std::scoped_lock lock(audioMutex);
	return channel[chanid].pan;
}

// -----------------------------------------------------------------------------
// Positional audio (2D, camera-locked listener)
// -----------------------------------------------------------------------------
void mixer_set_listener_2d(float x, float y)
{
	std::scoped_lock lock(audioMutex);
	g_listener_x = x;
	g_listener_y = y;
	if (g_3d_inited) audio_3d_set_listener_2d(x, y);
}

void sample_set_world_position(int chanid, float x, float y)
{
	if (chanid < 0 || chanid >= MAX_CHANNELS) {
		LOG_ERROR("sample_set_world_position: invalid channel %d", chanid);
		return;
	}
	std::scoped_lock lock(audioMutex);

	auto& ch = channel[chanid];
	if (!ch.voice) {
		LOG_ERROR("sample_set_world_position: channel %d is not on the voice path", chanid);
		return;
	}

	ch.is_positional = true;
	ch.world_x = x;
	ch.world_y = y;

	// Apply immediately so the first frame is already spatialized; the per-
	// frame update keeps it current as the listener or source moves later.
	if (g_3d_inited && ch.playing_sample) {
		audio_3d_apply_2d(ch.voice,
			x, y, ch.playing_sample->fx.channels);
	}
}

void sample_clear_world_position(int chanid)
{
	if (chanid < 0 || chanid >= MAX_CHANNELS) return;
	std::scoped_lock lock(audioMutex);

	auto& ch = channel[chanid];
	ch.is_positional = false;
	ch.world_x = ch.world_y = 0.0f;

	// Restore the channel's stored pan via SetOutputMatrix.
	if (ch.voice) {
		SetPan(ch.voice, ch.pan);
	}
}

void sample_start(int chanid, int samplenum, int loop)
{
	// Validate channel index against your fixed array
	if (chanid < 0 || chanid >= MAX_CHANNELS) {
		LOG_ERROR("sample_start: invalid channel %d", chanid);
		return;
	}

	std::scoped_lock lock(audioMutex);

	if (samplenum < 0 || samplenum >= static_cast<int>(lsamples.size()) ||
		lsamples[samplenum] == nullptr ||
		lsamples[samplenum]->state != SoundState::Loaded) {
		LOG_ERROR("Error: Attempting to play invalid sample %d on channel %d", samplenum, chanid);
		return;
	}

	// Check the backend BEFORE tearing down any existing voice on this
	// channel -- otherwise a post-shutdown call would leave the channel with
	// a destroyed voice and no replacement.
	if (!g_backend) {
		LOG_ERROR("sample_start: voice path unavailable (no audio backend)");
		return;
	}

	auto& ch = channel[chanid];

	// If this channel was previously running on the software-mixer / stream
	// path (sample_start_mixer or stream_start) and the caller didn't call
	// the matching stop, evict it from the mix list and clear mixer-path
	// state -- otherwise the mix loop would keep mixing the channel via the
	// new sample's data while XAudio2 also plays it, doubling output and
	// corrupting state.
	audio_list.remove(chanid);
	ch.stream_type = 0;
	ch.pos_q32     = 0;
	ch.step_q32    = (1ull << 32);
	// A release fade (sample_end_mixer) only ever decays inside the mix loop,
	// so once the channel leaves the mix list an armed step would otherwise
	// stay set forever and keep mixer_set_group_volume skipping this voice.
	fade_step[chanid] = 0.0;

	// If there is an existing voice on this channel, stop and destroy it.
	if (ch.voice) {
		g_backend->VoiceStop(ch.voice);
		g_backend->VoiceFlush(ch.voice);
		g_backend->VoiceDestroy(ch.voice);
		ch.voice = nullptr;
	}

	auto& sample = lsamples[samplenum];

	ch.voice = g_backend->VoiceCreate(sample->fx);
	if (!ch.voice) {
		LOG_ERROR("Failed to create voice for sample %d", sample->num);
		// We already tore down the previous voice; leave the channel in a
		// clean stopped state so the next sample_playing call doesn't lie.
		ch.isPlaying = false;
		ch.state = SoundState::Stopped;
		ch.playing_sample.reset();
		return;
	}

	// Initialize channel state.
	ch.isPlaying = true;
	ch.state = SoundState::Playing;   // Important: keep state consistent for voice channels
	ch.looping = loop;
	ch.volume = 255;
	ch.pan = 128;
	ch.group = mixer_group_for_start(chanid, /*is_stream=*/false);
	ch.frequency = sample->fx.rate;
	ch.loaded_sample_num = samplenum;
	ch.playing_sample = sample;       // pin SAMPLE memory for the backend's buffer reads
	ch.is_positional = false;         // fresh start; caller can opt in via sample_set_world_position
	ch.world_x = ch.world_y = 0.0f;

	// Submit the sample buffer to the voice.
	if (!g_backend->VoiceSubmit(ch.voice, static_cast<const uint8_t*>(sample->buffer),
			sample->dataSize, loop != 0)) {
		LOG_ERROR("sample_start: VoiceSubmit failed (sample=%d chan=%d)", samplenum, chanid);
		ch.isPlaying = false;
		ch.state = SoundState::Stopped;
		ch.playing_sample.reset();
		g_backend->VoiceDestroy(ch.voice);
		ch.voice = nullptr;
		return;
	}

	// We have to set the volume manually here to avoid a scoped_lock recursive error.
	const float gain = channel_gain(ch);
	ch.vol = gain;
	g_backend->VoiceSetVolume(ch.voice, gain);

	SetPan(ch.voice, ch.pan);

	// Start() can fail (rare, but possible on device reset, etc.). If it does,
	// don't leave the channel claiming to be playing -- the buffer is still
	// queued so BuffersQueued > 0 and sample_playing would return 1 forever.
	if (!g_backend->VoiceStart(ch.voice)) {
		LOG_ERROR("sample_start: Start failed (sample=%d chan=%d)", samplenum, chanid);
		g_backend->VoiceFlush(ch.voice);
		g_backend->VoiceDestroy(ch.voice);
		ch.voice = nullptr;
		ch.isPlaying = false;
		ch.state = SoundState::Stopped;
		ch.playing_sample.reset();
	}
}

int sample_playing(int chanid)
{
	if (chanid < 0 || chanid >= MAX_CHANNELS) {
		LOG_ERROR("sample_playing: invalid channel %d", chanid);
		return 0;
	}

	std::scoped_lock lock(audioMutex);
	auto& ch = channel[chanid];

	// Voice-path fix-up: if the XAudio2 queue has drained, the one-shot is
	// finished. Update bookkeeping here so queue-based callers (Sega speech,
	// etc.) don't get stuck waiting on an already-completed voice. The reap
	// loop in mixer_update does the same fix-up; this is the defensive path
	// for callers that poll sample_playing without driving mixer_update.
	if (ch.voice) {
		if (g_backend->VoiceBuffersQueued(ch.voice) == 0) {
			ch.isPlaying = false;
			ch.state = SoundState::Stopped;
			// The backend is no longer reading the buffer; release our
			// reference so sample_remove can actually free memory if the
			// slot was nulled.
			ch.playing_sample.reset();
		} else {
			ch.isPlaying = true;
			ch.state = SoundState::Playing;
		}
	}

	// ch.state is the canonical playback flag on both voice and mixer paths
	// (sample_start, sample_start_mixer, stream_start all set Playing; the
	// mix loop and end-of-sample logic transition to Stopped). ch.isPlaying
	// is only maintained on the voice path, so reading state is the path-
	// agnostic answer.
	return (ch.state == SoundState::Playing) ? 1 : 0;
}


void sample_end(int chanid)
{
	// Validate channel index against your fixed array
	if (chanid < 0 || chanid >= MAX_CHANNELS) {
		LOG_ERROR("sample_end: invalid channel %d", chanid);
		return;
	}

	std::scoped_lock lock(audioMutex);

	auto& ch = channel[chanid];

	// Stop looping for both paths.
	ch.looping = 0;

	// If this channel is using an XAudio2 voice and was looping, exit the loop.
	// Note: ExitLoop affects only buffers submitted with XAUDIO2_LOOP_INFINITE.
	if (ch.voice) {
		g_backend->VoiceExitLoop(ch.voice);
	}
}

void sample_start_mixer(int chanid, int samplenum, int loop)
{
	if (chanid < 0 || chanid >= MAX_CHANNELS) {
		LOG_ERROR("sample_start_mixer: invalid channel %d", chanid);
		return;
	}

	std::scoped_lock lock(audioMutex);

	if (samplenum < 0 || samplenum >= static_cast<int>(lsamples.size()) ||
		!lsamples[samplenum] ||
		lsamples[samplenum]->state != SoundState::Loaded) {
		LOG_ERROR("Error: Attempting to play invalid sample %d on channel %d", samplenum, chanid);
		return;
	}

	auto& ch = channel[chanid];

	// Cross-path cleanup, symmetric with sample_start: tear down any prior
	// voice on this channel so it doesn't linger as an orphan responding to
	// volume/pan/freq updates, and evict any prior mix-list membership so the
	// push_back below doesn't create a duplicate.
	if (ch.voice) {
		g_backend->VoiceStop(ch.voice);
		g_backend->VoiceFlush(ch.voice);
		g_backend->VoiceDestroy(ch.voice);
		ch.voice = nullptr;
	}
	audio_list.remove(chanid);

	ch.state = SoundState::Playing;
	ch.stream_type = static_cast<int>(SoundState::PCM);
	ch.loaded_sample_num = samplenum;
	ch.playing_sample = lsamples[samplenum]; // pin lifetime; survives sample_remove
	ch.looping = loop;
	ch.group = mixer_group_for_start(chanid, /*is_stream=*/false);
	// Restart during (or after) a sample_end_mixer release fade: disarm it and
	// bring the applied gain back to the channel's set level, so the sample
	// comes back at the loudness the driver configured, not the fade residue.
	fade_step[chanid] = 0.0;
	ch.vol = channel_gain(ch);
	ch.pos_q32 = 0;
	// step_q32 reflects sample-native-rate -> output-rate. For samples that were
	// resampled to SYS_FREQ at load (the default), this is exactly 1<<32 and the
	// mix loop's interp collapses to plain reads.
	const uint32_t native = ch.playing_sample->fx.rate;
	ch.step_q32 = (native > 0 && SYS_FREQ > 0)
		? (static_cast<uint64_t>(native) << 32) / static_cast<uint64_t>(SYS_FREQ)
		: (1ull << 32);
	// Voice-path positional state doesn't apply to the mixer path; clear it so
	// a later transition back to voice path starts from a clean baseline.
	ch.is_positional = false;
	ch.world_x = ch.world_y = 0.0f;

	audio_list.push_back(chanid);
	LOG_INFO("Playing Sample #%d :%s", samplenum, ch.playing_sample->name.c_str());
}

void sample_end_mixer(int chanid)
{
	if (chanid < 0 || chanid >= MAX_CHANNELS) {
		LOG_ERROR("sample_end_mixer: invalid channel %d", chanid);
		return;
	}
	std::scoped_lock lock(audioMutex);
	auto& ch = channel[chanid];
	ch.looping = 0;
	// Arm the release fade (see fade_step at the top of the file): walk the
	// applied gain to zero over MIXER_END_FADE_MS and stop there, instead of
	// letting the sample run to its data end and stop at whatever level the
	// final samples happen to hold.
	if (!ch.voice && ch.state == SoundState::Playing && ch.vol > 0.0 && SYS_FREQ > 0)
		fade_step[chanid] = ch.vol / ((double)SYS_FREQ * MIXER_END_FADE_MS / 1000.0);
}

void sample_stop_mixer(int chanid)
{
	if (chanid < 0 || chanid >= MAX_CHANNELS) {
		LOG_ERROR("sample_stop_mixer: invalid channel %d", chanid);
		return;
	}
	std::scoped_lock lock(audioMutex);
	stop_channel_locked(chanid);
}

// Legacy alias - the previous implementation incorrectly fed a 0..255 value
// into a 0..100 function. Now identical to sample_set_volume so both paths
// share the same linear per-channel volume.
void sample_set_volume_mixer(int chanid, int volume255)
{
	sample_set_volume(chanid, volume255);
}

// Start a stream on the given channel. bits must be 8 or 16; frame_rate > 0;
// stereo selects mono (false) or interleaved stereo (true) buffer layout.
void stream_start(int chanid, int /*stream*/, int bits, int frame_rate, bool stereo)
{
	if (chanid < 0 || chanid >= MAX_CHANNELS) {
		LOG_ERROR("stream_start: invalid channel %d", chanid);
		return;
	}
	if (frame_rate <= 0) {
		LOG_ERROR("stream_start: invalid frame_rate %d (must be > 0)", frame_rate);
		return;
	}
	if (bits != 8 && bits != 16) {
		LOG_ERROR("stream_start: unsupported bits=%d (only 8 or 16 supported)", bits);
		return;
	}

	std::scoped_lock lock(audioMutex);

	auto& ch = channel[chanid];

	// Cross-path cleanup, symmetric with sample_start / sample_start_mixer:
	// tear down any prior voice so it doesn't linger as an orphan responding
	// to volume/pan/freq updates, and evict any prior mix-list membership so
	// the push_back below doesn't create a duplicate.
	if (ch.voice) {
		g_backend->VoiceStop(ch.voice);
		g_backend->VoiceFlush(ch.voice);
		g_backend->VoiceDestroy(ch.voice);
		ch.voice = nullptr;
	}
	audio_list.remove(chanid);

	// Same fade cleanup as sample_start_mixer: a leftover release fade must
	// not decay a freshly started stream to silence.
	ch.group = mixer_group_for_start(chanid, /*is_stream=*/true);
	fade_step[chanid] = 0.0;
	ch.vol = channel_gain(ch);
	g_streamAA[chanid].disable();   // enabled again by stream_set_native_rate if needed
	g_streamQ[chanid].clear();

	// Build the per-frame stream SAMPLE inline -- create_sample takes its own
	// lock so we can't call it from inside this scope without re-entering the
	// mutex. The SAMPLE owns the buffer that stream_update writes into each
	// frame; the channel pins its lifetime via playing_sample.
	auto sample = std::make_shared<SAMPLE>();
	sample->num  = ++sound_id;
	sample->name = "STREAM" + std::to_string(sample->num);

	LOG_INFO("Creating Audio Sample with name %s and sound id %d", sample->name.c_str(), sample->num);

	sample->fx.format_tag     = AAE_WAVE_FORMAT_PCM;
	sample->fx.channels      = stereo ? 2 : 1;
	sample->fx.rate = SYS_FREQ;
	sample->fx.bits = bits;
	sample->fx.block_align    = sample->fx.channels * (bits / 8);
	sample->fx.avg_bytes_sec = sample->fx.rate * sample->fx.block_align;
	sample->fx.cb_size         = 0;
	sample->state             = SoundState::Loaded;

	const int len = SYS_FREQ / frame_rate;
	const uint32_t channels = sample->fx.channels;
	sample->sampleCount = static_cast<uint32_t>(len) * channels;
	sample->dataSize    = sample->sampleCount * (bits / 8);

	if (bits == 8) {
		sample->data8 = std::make_unique<uint8_t[]>(sample->dataSize);
		std::memset(sample->data8.get(), 0, sample->dataSize);
		sample->buffer = sample->data8.get();
	} else {
		sample->data16 = std::make_unique<int16_t[]>(sample->sampleCount);
		std::memset(sample->data16.get(), 0, sample->dataSize);
		sample->buffer = sample->data16.get();
	}

	lsamples.push_back(sample);
	ch.playing_sample = sample;

	ch.state             = SoundState::Playing;
	ch.loaded_sample_num = sample->num;
	ch.looping           = 1;
	ch.pos_q32           = 0;
	// Default step: buffer is at SYS_FREQ, mixer reads at SYS_FREQ -> no rate conversion.
	// Call stream_set_native_rate to override (e.g. for a 96 kHz chip emulator).
	ch.step_q32          = (1ull << 32);
	ch.stream_type       = static_cast<int>(SoundState::Stream);
	// Voice-path positional state doesn't apply to streams; clear it so a
	// later transition back to voice path starts from a clean baseline.
	ch.is_positional     = false;
	ch.world_x = ch.world_y = 0.0f;

	audio_list.push_back(chanid);
}

// Create a mono stream:
void stream_start(int chanid, int stream, int bits, int frame_rate)
{
	LOG_INFO("Starting a mono stream");
	stream_start(chanid, stream, bits, frame_rate, /*stereo=*/false);
}

void stream_stop(int chanid, int /*stream*/)
{
	if (chanid < 0 || chanid >= MAX_CHANNELS) {
		LOG_ERROR("stream_stop: invalid channel %d", chanid);
		return;
	}
	std::scoped_lock lock(audioMutex);
	// Streams build a private SAMPLE in stream_start and register it in
	// lsamples; evict it here or every start/stop cycle leaks a buffer-sized
	// registry entry until mixer_end. Null the slot (never erase) so the
	// other samples' num == index invariant stays intact -- same policy as
	// sample_remove. Must run before stop_channel_locked, which clears the
	// fields checked here.
	auto& ch = channel[chanid];
	if (ch.stream_type == static_cast<int>(SoundState::Stream) &&
	    ch.loaded_sample_num >= 0 &&
	    ch.loaded_sample_num < static_cast<int>(lsamples.size()) &&
	    lsamples[ch.loaded_sample_num] == ch.playing_sample) {
		lsamples[ch.loaded_sample_num].reset();
	}
	g_streamQ[chanid] = StreamQueue{};   // release the queued and spare buffers
	stop_channel_locked(chanid);
}

// Re-anchor a stream channel's fractional read position to the buffer that was
// just refilled. step_q32 is floor-truncated, so at non-integer rate ratios
// (e.g. 96000 -> 44100) a frame's worth of steps lands a few 2^-32 ticks SHORT
// of the buffer end instead of exactly on it. Without this snap the next mix
// starts by reading the END of the fresh buffer (idx = last, frac ~1.0 --
// audio from one frame in the future), then wraps and skips the buffer's first
// couple of samples: an audible click every frame (60 Hz static). Integer
// ratios (96k -> 48k) have an exact step and never exposed this.
static void stream_reanchor_locked(CHANNEL& ch, const SAMPLE& sample)
{
	const uint32_t chans = std::max<uint32_t>(1, sample.fx.channels);
	const uint64_t total_q32 = static_cast<uint64_t>(sample.sampleCount / chans) << 32;
	if (total_q32 == 0) return;
	// Clean overshoot: keep the sub-sample remainder. Truncation shortfall
	// (or any larger lag -- that data is overwritten anyway): restart at 0.
	ch.pos_q32 = (ch.pos_q32 >= total_q32) ? (ch.pos_q32 - total_q32) : 0;
}

// Queue one frame of stream data (see StreamQueue). Caller holds audioMutex.
static void stream_enqueue_locked(int chanid, const uint8_t* data, size_t bytes)
{
	auto& q = g_streamQ[chanid];
	std::vector<uint8_t> buf;
	if (q.frames.size() >= StreamQueue::kMax) {
		buf = std::move(q.frames.front());   // drop the oldest unmixed frame
		q.frames.pop_front();
	} else if (!q.spare.empty()) {
		buf = std::move(q.spare.back());
		q.spare.pop_back();
	}
	buf.assign(data, data + bytes);
	q.frames.push_back(std::move(buf));
	q.unsignaled = std::min(q.unsignaled + 1, q.frames.size());
}

// Called by mixer_update before it signals a mix: of the frames written since
// the previous signal, keep only the newest, so each signal owns at most one
// frame per stream. Caller holds audioMutex.
static void stream_seal_frames_locked()
{
	for (auto& q : g_streamQ) {
		if (q.unsignaled > 1) {
			const auto last = q.frames.end() - 1;
			const auto first = last - static_cast<std::ptrdiff_t>(q.unsignaled - 1);
			for (auto it = first; it != last; ++it) q.spare.push_back(std::move(*it));
			q.frames.erase(first, last);
		}
		q.unsignaled = 0;
	}
}

// Move the oldest queued frame into the channel's buffer ahead of a mix pass.
// Filtering and the position re-anchor happen here, in mix order, so the
// anti-alias state stays continuous. Caller holds audioMutex.
static void stream_dequeue_locked(int chanid)
{
	auto& q = g_streamQ[chanid];
	q.fresh = false;
	if (q.frames.empty()) return;
	std::vector<uint8_t> buf = std::move(q.frames.front());
	q.frames.pop_front();

	auto& ch = channel[chanid];
	auto& sample = ch.playing_sample;
	if (ch.state == SoundState::Playing &&
	    ch.stream_type == static_cast<int>(SoundState::Stream) &&
	    sample && buf.size() == sample->dataSize) {
		if (sample->data16) {
			std::memcpy(sample->data16.get(), buf.data(), sample->dataSize);
			g_streamAA[chanid].process16(sample->data16.get(), sample->sampleCount, sample->fx.channels);
			stream_reanchor_locked(ch, *sample);
			q.fresh = true;
		} else if (sample->data8) {
			std::memcpy(sample->data8.get(), buf.data(), sample->dataSize);
			g_streamAA[chanid].process8(sample->data8.get(), sample->sampleCount, sample->fx.channels);
			stream_reanchor_locked(ch, *sample);
			q.fresh = true;
		}
	}
	q.spare.push_back(std::move(buf));
}

void stream_update(int chanid, short* data)
{
	if (chanid < 0 || chanid >= MAX_CHANNELS) {
		LOG_ERROR("stream_update: invalid channel %d", chanid);
		return;
	}
	std::scoped_lock lock(audioMutex);
	// Resolve through the channel's pinned sample, not the registry: the
	// stream buffer belongs to this channel, and a registry lookup goes
	// stale (updates silently stop while the old buffer keeps looping) if
	// the lsamples slot is ever nulled.
	auto& ch = channel[chanid];
	if (ch.state == SoundState::Playing &&
	    ch.stream_type == static_cast<int>(SoundState::Stream)) {
		auto& sample = ch.playing_sample;
		if (sample && sample->data16)
			stream_enqueue_locked(chanid, reinterpret_cast<const uint8_t*>(data), sample->dataSize);
	}
}

void stream_update(int chanid, unsigned char* data)
{
	if (chanid < 0 || chanid >= MAX_CHANNELS) {
		LOG_ERROR("stream_update: invalid channel %d", chanid);
		return;
	}
	std::scoped_lock lock(audioMutex);
	auto& ch = channel[chanid];
	if (ch.state == SoundState::Playing &&
	    ch.stream_type == static_cast<int>(SoundState::Stream)) {
		auto& sample = ch.playing_sample;
		if (sample && sample->data8)
			stream_enqueue_locked(chanid, data, sample->dataSize);
	}
}

// -----------------------------------------------------------------------------
// stream_set_native_rate
// Resize a stream's buffer to native_rate frames-per-second (instead of SYS_FREQ)
// and set the channel's resampling step so the mix loop does source->output rate
// conversion inline. New buffer holds the same duration (1 / fps seconds) as
// before, just at the new rate.
//
// After this call, the chip emulator should write native_rate / fps frames per
// stream_update, and the mixer will interpolate them to SYS_FREQ on the fly.
// -----------------------------------------------------------------------------
void stream_set_native_rate(int chanid, int native_rate)
{
	if (chanid < 0 || chanid >= MAX_CHANNELS || native_rate <= 0 || SYS_FREQ <= 0) {
		LOG_ERROR("stream_set_native_rate: invalid args (chanid=%d, rate=%d)", chanid, native_rate);
		return;
	}
	std::scoped_lock lock(audioMutex);

	auto& ch = channel[chanid];
	if (ch.stream_type != static_cast<int>(SoundState::Stream) || !ch.playing_sample) {
		LOG_ERROR("stream_set_native_rate: channel %d is not a stream", chanid);
		return;
	}

	auto& sample = ch.playing_sample;
	const uint32_t channels = std::max<uint32_t>(1, sample->fx.channels);
	const uint32_t old_rate = std::max<uint32_t>(1, sample->fx.rate);
	const uint32_t old_frames = sample->sampleCount / channels;

	// Preserve duration: new_frames / native_rate == old_frames / old_rate.
	uint32_t new_frames = static_cast<uint32_t>(
		(static_cast<uint64_t>(old_frames) * static_cast<uint64_t>(native_rate)) / old_rate);
	if (new_frames == 0) new_frames = 1;

	const uint32_t bits = sample->fx.bits;
	const uint32_t new_sample_count = new_frames * channels;
	const uint32_t new_data_size = new_sample_count * (bits / 8);

	// Reallocate the PCM buffer at the new size.
	if (bits == 8) {
		sample->data8 = std::make_unique<uint8_t[]>(new_data_size);
		std::memset(sample->data8.get(), 0, new_data_size);
		sample->buffer = sample->data8.get();
		sample->data16.reset();
	} else {
		sample->data16 = std::make_unique<int16_t[]>(new_sample_count);
		std::memset(sample->data16.get(), 0, new_data_size);
		sample->buffer = sample->data16.get();
		sample->data8.reset();
	}

	sample->fx.rate  = native_rate;
	sample->fx.avg_bytes_sec = sample->fx.rate * sample->fx.block_align;
	sample->sampleCount = new_sample_count;
	sample->dataSize    = new_data_size;

	// Frames queued at the old size no longer fit the buffer.
	g_streamQ[chanid].clear();

	// Reset position and set the resampling step (source frames per output frame).
	ch.pos_q32  = 0;
	ch.step_q32 = (static_cast<uint64_t>(native_rate) << 32) / static_cast<uint64_t>(SYS_FREQ);

	LOG_INFO("stream_set_native_rate: chan %d -> %d Hz, buffer %u frames (step_q32=0x%llX)",
		chanid, native_rate, new_frames, static_cast<unsigned long long>(ch.step_q32));

	// Native rate above the output rate: the mix loop decimates, so band-limit
	// first (see StreamAA). Otherwise make sure the filter is off.
	if (native_rate > SYS_FREQ) {
		const double fc = 0.45 * (double)SYS_FREQ;
		g_streamAA[chanid].configure((double)native_rate, fc);
		LOG_INFO("stream_set_native_rate: chan %d anti-alias enabled (8th-order Butterworth, %d Hz native, fc %.0f Hz)",
			chanid, native_rate, fc);
	} else {
		g_streamAA[chanid].disable();
	}
}

void restore_audio()
{
	sound_paused = false;
	// g_master_pct is the canonical level; it may have changed while paused.
	if (g_backend) g_backend->SetMasterVolume(VolumePercentToLinear(g_master_pct));
}

void pause_audio()
{
	sound_paused = true;
	if (g_backend) g_backend->SetMasterVolume(0.0f);
#ifdef USE_VUMETER
	mixer_reset_vu();
#endif
}

// -----------------------------------------------------------------------------
// create_sample
// Allocates an empty PCM sample buffer.
// - sampleCount is stored as "elements" (samples), i.e., frames * channels.
// - dataSize is bytes = sampleCount * (bits/8).
// -----------------------------------------------------------------------------
int create_sample(int bits, bool is_stereo, int freq, int len, const std::string& name)
{
	// Minimal input guards
	if (freq <= 0 || len <= 0) {
		LOG_ERROR("create_sample: invalid freq=%d or len=%d", freq, len);
		return -1;
	}

	// Normalize bits (support 8 or 16); fallback to 16-bit on odd inputs
	if (bits != 8 && bits != 16) {
		LOG_ERROR("create_sample: unsupported bits=%d, defaulting to 16-bit", bits);
		bits = 16;
	}

	auto sample = std::make_shared<SAMPLE>();
	// num/name are assigned under audioMutex at registration below -- see
	// load_sample_from_buffer (num == index invariant).

	sample->fx.format_tag = AAE_WAVE_FORMAT_PCM;
	sample->fx.channels = is_stereo ? 2 : 1;
	sample->fx.rate = freq;
	sample->fx.bits = bits;
	sample->fx.block_align = sample->fx.channels * (bits / 8);
	sample->fx.avg_bytes_sec = sample->fx.rate * sample->fx.block_align;
	sample->fx.cb_size = 0; // PCM baseline
	sample->state = SoundState::Loaded;

	// len is in FRAMES; store "elements" (interleaved samples)
	const uint32_t channels = sample->fx.channels;
	sample->sampleCount = static_cast<uint32_t>(len) * channels;
	sample->dataSize = sample->sampleCount * (bits / 8);

	if (bits == 8) {
		sample->data8 = std::make_unique<uint8_t[]>(sample->dataSize);
		std::memset(sample->data8.get(), 0, sample->dataSize);
		sample->buffer = sample->data8.get();
	}
	else { // 16-bit
		sample->data16 = std::make_unique<int16_t[]>(sample->sampleCount);
		std::memset(sample->data16.get(), 0, sample->dataSize);
		sample->buffer = sample->data16.get();
	}

	{
		std::scoped_lock lock(audioMutex);
		sample->num = ++sound_id;
		sample->name = (name == "STREAM") ? name + std::to_string(sample->num) : name;
		lsamples.push_back(sample);
	}
	LOG_INFO("Creating Audio Sample with name %s and sound id %d", sample->name.c_str(), sample->num);
	return sample->num;
}

std::string numToName(int num)
{
	std::scoped_lock lock(audioMutex);
	for (const auto& sample : lsamples) {
		if (sample && sample->num == num) {
			return sample->name;
		}
	}
	LOG_ERROR("Name not found for Sample #%d!", num);
	return "";
}

int nameToNum(const std::string& name)
{
	std::scoped_lock lock(audioMutex);
	for (const auto& sample : lsamples) {
		if (sample && sample->name == name) {
			return sample->num;
		}
	}
	return -1;
}

// Now that sample_remove can null slots, num and index are identical (the
// invariant is preserved by never erasing). This is kept for API compat.
int snumlookup(int snum)
{
	std::scoped_lock lock(audioMutex);
	if (snum < 0 || snum >= static_cast<int>(lsamples.size())) {
		LOG_ERROR("Sample number not found in lookup: %d", snum);
		return -1;
	}
	if (!lsamples[snum]) {
		LOG_ERROR("Sample number %d has been removed", snum);
		return -1;
	}
	return snum;
}

// -----------------------------------------------------------------------------
// mixer_alloc_channel
// Find the lowest free channel in [low, high). "Free" = no XAudio2 voice, no
// pinned playing_sample, not currently in the software mix list. The mutex
// protects the lookup against concurrent state changes, but the gap between
// returning the channel index and the caller's stream_start / sample_start
// is unsynchronized -- callers should allocate from one thread.
// -----------------------------------------------------------------------------
int mixer_alloc_channel(int low, int high)
{
	if (low < 0) low = 0;
	if (high > MAX_CHANNELS) high = MAX_CHANNELS;
	if (low >= high) return -1;

	std::scoped_lock lock(audioMutex);
	for (int i = low; i < high; ++i) {
		const auto& ch = channel[i];
		if (ch.voice) continue;          // voice-path slot in use
		if (ch.playing_sample) continue; // mixer-path slot in use
		// Defensive: also exclude anything that's currently in the mix list.
		if (std::find(audio_list.begin(), audio_list.end(), i) != audio_list.end())
			continue;
		return i;
	}
	LOG_ERROR("mixer_alloc_channel: no free channel in [%d, %d)", low, high);
	return -1;
}

// -----------------------------------------------------------------------------
// save_sample_to_buffer
// Export a loaded sample to a WAV file format buffer.
// The caller is responsible for writing the buffer to disk using their
// own file I/O utilities.
//
// Parameters:
//   samplenum  - sample ID to export
//   out_buffer - output vector that will receive the WAV file data
//
// Returns:
//   true on success, false on failure
// -----------------------------------------------------------------------------
bool save_sample_to_buffer(int samplenum, std::vector<uint8_t>& out_buffer)
{
	std::scoped_lock lock(audioMutex);
	
	if (samplenum < 0 || samplenum >= static_cast<int>(lsamples.size())) {
		LOG_ERROR("save_sample_to_buffer: invalid samplenum %d", samplenum);
		return false;
	}

	const auto& sample = lsamples[samplenum];
	if (!sample) {
		LOG_ERROR("save_sample_to_buffer: sample %d is null", samplenum);
		return false;
	}

	// Calculate sizes
	uint32_t subchunk1Size = 16;
	uint32_t subchunk2Size = static_cast<uint32_t>(sample->dataSize);
	uint32_t chunkSize = 4 + (8 + subchunk1Size) + (8 + subchunk2Size);
	
	// Total file size: RIFF header (8) + chunkSize
	size_t totalSize = 8 + chunkSize;
	out_buffer.clear();
	out_buffer.reserve(totalSize);
	
	// Helper lambda to append data to buffer
	auto append = [&out_buffer](const void* data, size_t size) {
		const uint8_t* bytes = static_cast<const uint8_t*>(data);
		out_buffer.insert(out_buffer.end(), bytes, bytes + size);
	};
	
	// Write RIFF header
	append("RIFF", 4);
	append(&chunkSize, 4);
	append("WAVE", 4);
	
	// Write fmt chunk
	append("fmt ", 4);
	append(&subchunk1Size, 4);
	append(&sample->fx.format_tag, 2);
	append(&sample->fx.channels, 2);
	append(&sample->fx.rate, 4);
	append(&sample->fx.avg_bytes_sec, 4);
	append(&sample->fx.block_align, 2);
	append(&sample->fx.bits, 2);
	
	// Write data chunk
	append("data", 4);
	append(&subchunk2Size, 4);
	
	if (sample->fx.bits == 8 && sample->data8) {
		append(sample->data8.get(), sample->dataSize);
	}
	else if (sample->fx.bits == 16 && sample->data16) {
		append(sample->data16.get(), sample->dataSize);
	}
	else {
		LOG_ERROR("save_sample_to_buffer: no valid sample data for sample %d", samplenum);
		out_buffer.clear();
		return false;
	}

	LOG_INFO("Sample '%s' exported to buffer (%zu bytes)", sample->name.c_str(), out_buffer.size());
	return true;
}

#ifdef USE_VUMETER
void mixer_get_vu(float* left, float* right)
{
	if (left)  *left = std::clamp(g_vuL.load(std::memory_order_relaxed), 0.0f, 1.0f);
	if (right) *right = std::clamp(g_vuR.load(std::memory_order_relaxed), 0.0f, 1.0f);
}

void mixer_reset_vu()
{
	g_vuL.store(0.0f, std::memory_order_relaxed);
	g_vuR.store(0.0f, std::memory_order_relaxed);
}
#endif

void mixer_set_master_volume(int volumePercent)
{
	volumePercent = std::clamp(volumePercent, 0, 100);
	g_master_pct = volumePercent;
	const float amplitude = VolumePercentToLinear(volumePercent);

	// The backend gain is the mute while paused (pause_audio). Record the new
	// level now; restore_audio pushes g_master_pct to the backend. Pushing it
	// here would un-mute a paused game and, worse, restore_audio used to put
	// the pre-pause level back, discarding a menu adjustment made while paused.
	if (g_backend && !sound_paused) g_backend->SetMasterVolume(amplitude);

	float dB = (amplitude > 0.0f) ? 20.0f * log10f(amplitude) : -1000.0f;
	LOG_INFO("Master volume: %d%% -> %.2f dB -> %.6f linear%s", volumePercent, dB, amplitude,
		sound_paused ? " (deferred: paused)" : "");
}

float mixer_get_master_volume()
{
	return g_backend ? g_backend->GetMasterVolume() : 1.0f;
}

int mixer_get_master_volume_percent()
{
	return g_master_pct;
}

// Re-derive every channel tagged with `group` (stopped ones too; the next
// start re-derives anyway). A software-mixer channel mid release fade is
// left alone: its ch.vol is walking to zero and will stop there. Fades never
// apply to voice-path channels, so those are always updated. Caller holds
// audioMutex.
static void regroup_channels_locked(int group)
{
	for (int i = 0; i < MAX_CHANNELS; ++i) {
		auto& ch = channel[i];
		if (ch.group != group) continue;
		if (!ch.voice && fade_step[i] > 0.0) continue;
		const float gain = channel_gain(ch);
		ch.vol = static_cast<double>(gain);
		if (ch.voice && g_backend) g_backend->VoiceSetVolume(ch.voice, gain);
	}
}

void mixer_set_group_volume(int group, int volume255)
{
	if (group <= MIXER_GROUP_NONE || group >= MIXER_GROUP_COUNT) {
		LOG_ERROR("mixer_set_group_volume: invalid group %d", group);
		return;
	}
	volume255 = std::clamp(volume255, 0, 255);

	std::scoped_lock lock(audioMutex);
	if (g_group_vol[group] == volume255) return;
	g_group_vol[group] = volume255;
	regroup_channels_locked(group);

	LOG_INFO("Group volume: group %d -> %d (%.2f dB)", group, volume255,
		20.0f * log10f(std::max(VolumeKnobByteToLinear(volume255), 1e-6f)));
}

int mixer_get_group_volume(int group)
{
	if (group < 0 || group >= MIXER_GROUP_COUNT) return 255;
	std::scoped_lock lock(audioMutex);
	return g_group_vol[group];
}

void mixer_set_driver_sample_volume(int volume255)
{
	volume255 = std::clamp(volume255, 0, 255);

	std::scoped_lock lock(audioMutex);
	if (g_driver_sample_vol == volume255) return;
	g_driver_sample_vol = volume255;
	regroup_channels_locked(MIXER_GROUP_SAMPLE);

	LOG_INFO("Driver sample volume -> %d (linear %.3f)", volume255, VolumeByteToLinear(volume255));
}

int mixer_get_driver_sample_volume()
{
	std::scoped_lock lock(audioMutex);
	return g_driver_sample_vol;
}

int mixer_get_output_channels()
{
	return g_backend ? static_cast<int>(g_backend->OutputChannelCount()) : 0;
}

uint32_t mixer_get_output_channel_mask()
{
	return g_backend ? g_backend->OutputChannelMask() : 0u;
}

void samples_stop_all()
{
	std::scoped_lock lock(audioMutex);
	for (int i = 0; i < MAX_CHANNELS; ++i) {
		stop_channel_locked(i);
	}
	// stop_channel_locked removed each chanid from audio_list individually;
	// clear() is cheap insurance against any membership drift.
	audio_list.clear();
}

// ------------------ small helpers for MP3 detection -------------------------------
// These are only used onthe off chance an MP3 doesn't strt with "MP3" in the ID tag.
// ----------------------------------------------------------------------------------
#ifdef MP3_DECODE
static inline bool has_id3v2(const unsigned char* p, size_t n) {
	return (n >= 10 && p[0] == 'I' && p[1] == 'D' && p[2] == '3');
}

static inline size_t skip_id3v2(const unsigned char* p, size_t n) {
	if (!has_id3v2(p, n)) return 0;
	// ID3v2 header is 10 bytes; size is syncsafe at bytes 6..9
	if (n < 10) return 0;
	size_t sz = ((p[6] & 0x7F) << 21) | ((p[7] & 0x7F) << 14) | ((p[8] & 0x7F) << 7) | (p[9] & 0x7F);
	return (sz > n - 10) ? 10 : (10 + sz); // guard overflow
}

static inline bool looks_like_mpeg_frame(const unsigned char* p, size_t n) {
	// Minimal sync: 0xFFF sync bits plus version/layer not all invalid
	if (n < 2) return false;
	return (p[0] == 0xFF) && ((p[1] & 0xE0) == 0xE0);
}
#endif

// =====================================================================
// WAV
// =====================================================================
int processWaveDataBuffer(const unsigned char* buffer, size_t bufferSize, SAMPLE* audioFile) {
	if (bufferSize < 12) {
		LOG_ERROR("Invalid WAV buffer size.");
		return -1;
	}

	if (std::memcmp(buffer, "RIFF", 4) != 0 || std::memcmp(buffer + 8, "WAVE", 4) != 0) {
		LOG_ERROR("Invalid WAV header.");
		return -1;
	}

	size_t pos = 12;
	bool haveFmt = false;
	bool haveData = false;

	// pos <= bufferSize is checked first (the RIFF pad byte can leave pos one past
	// the end), then the 8-byte chunk header must fit in what is left.
	while (pos <= bufferSize && bufferSize - pos >= 8) {
		char chunkID[5] = {};
		std::memcpy(chunkID, buffer + pos, 4);
		pos += 4;

		uint32_t chunkSize = 0;
		std::memcpy(&chunkSize, buffer + pos, sizeof(uint32_t));
		pos += 4;

		// Bounds check for the declared chunk size
		// (written as a subtraction so a huge chunkSize cannot wrap; pos <= bufferSize here)
		if (chunkSize > bufferSize - pos) {
			LOG_ERROR("WAV chunk overruns buffer (chunk '%c%c%c%c', size=%u)",
				chunkID[0], chunkID[1], chunkID[2], chunkID[3], chunkSize);
			return -1;
		}

		const size_t chunkStart = pos;

		if (std::strncmp(chunkID, "fmt ", 4) == 0) {
			if (chunkSize < 16) {
				LOG_ERROR("WAV fmt chunk too small.");
				return -1;
			}

			std::memcpy(&audioFile->fx.format_tag, buffer + pos, sizeof(uint16_t));
			std::memcpy(&audioFile->fx.channels, buffer + pos + 2, sizeof(uint16_t));
			std::memcpy(&audioFile->fx.rate, buffer + pos + 4, sizeof(uint32_t));
			std::memcpy(&audioFile->fx.avg_bytes_sec, buffer + pos + 8, sizeof(uint32_t));
			std::memcpy(&audioFile->fx.block_align, buffer + pos + 12, sizeof(uint16_t));
			std::memcpy(&audioFile->fx.bits, buffer + pos + 14, sizeof(uint16_t));

			// Reject anything that isn't plain integer PCM. Other tags
			// (WAVE_FORMAT_IEEE_FLOAT=3, WAVE_FORMAT_EXTENSIBLE=0xFFFE,
			// WAVE_FORMAT_ALAW=6, WAVE_FORMAT_MULAW=7, ADPCM variants, etc.)
			// would silently feed non-PCM bytes through the 8/16-bit code paths
			// and produce noise. Callers should pre-convert these files.
			if (audioFile->fx.format_tag != AAE_WAVE_FORMAT_PCM) {
				LOG_ERROR("WAV: unsupported wFormatTag 0x%04X (only AAE_WAVE_FORMAT_PCM/1 is supported)",
					audioFile->fx.format_tag);
				return -1;
			}
			if (audioFile->fx.channels < 1 || audioFile->fx.channels > 2) {
				LOG_ERROR("WAV: unsupported channel count %u (only mono/stereo supported)",
					audioFile->fx.channels);
				return -1;
			}
			// Later code divides by / allocates from these.
			if (audioFile->fx.rate == 0) {
				LOG_ERROR("WAV: invalid sample rate 0");
				return -1;
			}
			if (audioFile->fx.block_align == 0) {
				LOG_ERROR("WAV: invalid block align 0");
				return -1;
			}
			haveFmt = true;

			pos += chunkSize;
		}
		else if (std::strncmp(chunkID, "data", 4) == 0) {
			if (!haveFmt) {
				LOG_ERROR("WAV data before fmt.");
				return -1;
			}

			audioFile->dataSize = chunkSize;

			if (audioFile->fx.bits == 8) {
				audioFile->data8 = std::make_unique<uint8_t[]>(chunkSize);
				std::memcpy(audioFile->data8.get(), buffer + pos, chunkSize);
				audioFile->buffer = audioFile->data8.get();
				audioFile->sampleCount = static_cast<uint32_t>(chunkSize); // 8-bit = 1 byte/sample
				haveData = true;
			}
			else if (audioFile->fx.bits == 16) {
				size_t sampleCount = chunkSize / sizeof(int16_t);
				audioFile->data16 = std::make_unique<int16_t[]>(sampleCount);
				std::memcpy(audioFile->data16.get(), buffer + pos, sampleCount * sizeof(int16_t));
				audioFile->buffer = audioFile->data16.get();
				audioFile->sampleCount = static_cast<uint32_t>(sampleCount);
				// Even byte count: later users (voice submit, stream enqueue, WAV
				// writer) read dataSize bytes from data16, which holds exactly this many.
				audioFile->dataSize = static_cast<uint32_t>(sampleCount * sizeof(int16_t));
				haveData = true;
			}
			else {
				LOG_INFO("Unsupported bit depth: %d", audioFile->fx.bits);
				return -1;
			}

			pos += chunkSize;
		}
		else {
			// Skip unknown chunk payload
			pos += chunkSize;
		}

		// Pad to even boundary per RIFF spec
		if ((pos & 1u) != 0) {
			++pos;
		}

		// If we've read both fmt and data, we can stop
		if (haveFmt && haveData) break;

		// Guard against stalled loop
		if (pos <= chunkStart) {
			LOG_ERROR("WAV parser stalled.");
			return -1;
		}
	}

	audioFile->fx.cb_size = 0; // PCM baseline
	return haveData ? 0 : -1;
}

// =====================================================================
// MP3
// =====================================================================
#ifdef MP3_DECODE
int processMp3DataBuffer(const unsigned char* buffer, size_t bufferSize, SAMPLE* audioFile) {
	mp3dec_t mp3d;
	mp3dec_file_info_t info{};
	mp3dec_init(&mp3d);

	if (mp3dec_load_buf(&mp3d, buffer, bufferSize, &info, nullptr, nullptr) != 0) {
		LOG_ERROR("MP3 decode failed.");
		return -1;
	}

	audioFile->fx.format_tag = AAE_WAVE_FORMAT_PCM;
	audioFile->fx.channels = info.channels;
	audioFile->fx.rate = info.hz;
	audioFile->fx.bits = 16;
	audioFile->fx.block_align = info.channels * 2;
	audioFile->fx.avg_bytes_sec = info.hz * audioFile->fx.block_align;
	audioFile->fx.cb_size = 0; // important for PCM

	size_t sampleCount = info.samples; // total interleaved samples
	audioFile->dataSize = sampleCount * sizeof(int16_t);
	audioFile->data16 = std::make_unique<int16_t[]>(sampleCount);
	std::memcpy(audioFile->data16.get(), info.buffer, audioFile->dataSize);
	audioFile->buffer = audioFile->data16.get();
	audioFile->sampleCount = static_cast<uint32_t>(sampleCount);

	free(info.buffer);
	return 0;
}
#endif

// =====================================================================
// OGG
// =====================================================================
#ifdef OGG_DECODE
int processOggDataBuffer(const unsigned char* buffer, size_t bufferSize, SAMPLE* audioFile) {
	int error = 0;
	stb_vorbis* vorbis = stb_vorbis_open_memory(buffer, static_cast<int>(bufferSize), &error, nullptr);
	if (!vorbis || error) {
		LOG_ERROR("OGG decode failed.");
		return -1;
	}

	stb_vorbis_info info = stb_vorbis_get_info(vorbis);

	audioFile->fx.format_tag = AAE_WAVE_FORMAT_PCM;
	audioFile->fx.channels = info.channels;
	audioFile->fx.rate = info.sample_rate;
	audioFile->fx.bits = 16;
	audioFile->fx.block_align = info.channels * 2;
	audioFile->fx.avg_bytes_sec = info.sample_rate * audioFile->fx.block_align;
	audioFile->fx.cb_size = 0;

	// Total frames (per-channel samples), then convert to interleaved sample count
	const size_t totalFrames = stb_vorbis_stream_length_in_samples(vorbis);
	const size_t totalSamples = totalFrames * info.channels;
	if (totalSamples == 0 || totalSamples > INT_MAX) {
		LOG_ERROR("OGG decode failed: empty or oversized stream.");
		stb_vorbis_close(vorbis);
		return -1;
	}

	// Value-initialized, so a stream that ends early leaves silence.
	auto pcm = std::make_unique<int16_t[]>(totalSamples);

	// The last argument is the buffer size in shorts, not frames: passing the
	// frame count decodes only half of a stereo file. Returns frames decoded.
	const int decodedFrames = stb_vorbis_get_samples_short_interleaved(
		vorbis, info.channels, pcm.get(), static_cast<int>(totalSamples));
	stb_vorbis_close(vorbis);
	if (decodedFrames <= 0) {
		LOG_ERROR("OGG decode failed: no samples decoded.");
		return -1;
	}

	audioFile->dataSize = totalSamples * sizeof(int16_t);
	audioFile->data16 = std::move(pcm);
	audioFile->buffer = audioFile->data16.get();
	audioFile->sampleCount = static_cast<uint32_t>(totalSamples);
	return 0;
}
#endif

// =====================================================================
// Top-level loader: returns 1 on success, 0 on failure
// =====================================================================
int WavLoadFileInternal(unsigned char* buffer, int fileSize, SAMPLE* audioFile)
{
	const unsigned char* p = buffer;
	const size_t n = static_cast<size_t>(fileSize);

	// 1) WAV?
	if (n >= 12 && std::memcmp(p, "RIFF", 4) == 0 && std::memcmp(p + 8, "WAVE", 4) == 0) {
		LOG_INFO("Processing as WAV.");
		return (processWaveDataBuffer(p, n, audioFile) == 0) ? 1 : 0;
	}

	// 2) OGG?
#ifdef OGG_DECODE
	if (n >= 4 && std::memcmp(p, "OggS", 4) == 0) {
		LOG_INFO("Processing as OGG...");
		return (processOggDataBuffer(p, n, audioFile) == 0) ? 1 : 0;
	}
#endif

	// 3) MP3? (ID3 or raw MPEG frames)
#ifdef MP3_DECODE
	{
		size_t off = skip_id3v2(p, n);
		const unsigned char* q = (off < n) ? (p + off) : p;
		const size_t m = (off < n) ? (n - off) : n;

		if ((n >= 3 && std::memcmp(p, "ID3", 3) == 0) || looks_like_mpeg_frame(q, m)) {
			LOG_INFO("Processing as MP3...");
			return (processMp3DataBuffer(p, n, audioFile) == 0) ? 1 : 0;
		}
	}
#endif

	LOG_ERROR("Unknown audio format (no RIFF/WAVE, no OggS, no ID3/MPEG sync)");
	return 0;
}

// RESAMPLE

// ============================== Utilities ====================================

double dBToAmplitude(double db)
{
	return std::pow(10.0, db / 20.0);
}

void adjust_volume_dB(int16_t* samples, size_t num_samples, float dB)
{
	if (!samples || num_samples == 0) return;
	const double factor = std::pow(10.0, static_cast<double>(dB) / 20.0);
	for (size_t i = 0; i < num_samples; ++i) {
		const double s = static_cast<double>(samples[i]) * factor;
		const int32_t y = static_cast<int32_t>(std::llround(s));
		samples[i] = static_cast<int16_t>(std::clamp(
			y, static_cast<int32_t>(INT16_MIN), static_cast<int32_t>(INT16_MAX)));
	}
}

static inline int16_t saturate_i16(int32_t v)
{
	if (v > INT16_MAX) return INT16_MAX;
	if (v < INT16_MIN) return INT16_MIN;
	return static_cast<int16_t>(v);
}

static inline int16_t sample_at_safe_i16(const int16_t* s, int32_t n, int32_t idx)
{
	if (idx < 0) idx = 0;
	if (idx >= n) idx = n - 1;
	return s[idx];
}

static inline double catmull_rom_scalar(double p0, double p1, double p2, double p3, double x)
{
	const double a0 = -0.5 * p0 + 1.5 * p1 - 1.5 * p2 + 0.5 * p3;
	const double a1 = 1.0 * p0 - 2.5 * p1 + 2.0 * p2 - 0.5 * p3;
	const double a2 = -0.5 * p0 + 0.5 * p2;
	const double a3 = p1;
	return ((a0 * x + a1) * x + a2) * x + a3;
}

// ============================= Core resamplers ================================
// Endpoint-aligned mapping (i=0-src0, i=outN-1->srcN-1). OOB-safe.

static inline void linear_into_core(const int16_t* in, int32_t inN,
	int16_t* out, int32_t outN)
{
	if (inN <= 0 || outN <= 0) return;

	if (inN == 1) { std::fill(out, out + outN, in[0]); return; }
	if (outN == 1) { out[0] = in[0]; return; }

	// 32.32 fixed-point position. step is chosen so that pos = i * step
	// reaches (inN-1) << 32 at i = outN-1 (modulo integer-division rounding),
	// giving the same endpoint-aligned mapping as the float reference.
	// Linear interpolation between two int16 values is provably in int16
	// range, so no saturation is needed; rounding is half-LSB-up.
	const uint64_t step = (static_cast<uint64_t>(inN - 1) << 32)
	                      / static_cast<uint64_t>(outN - 1);
	uint64_t pos = 0;

	const int32_t last_idx = inN - 1;
	for (int32_t i = 0; i < outN; ++i) {
		const int32_t idx = static_cast<int32_t>(pos >> 32);
		if (idx >= last_idx) {
			out[i] = in[last_idx];
		} else {
			// Q15 fraction = top 15 bits of the 32 fractional bits of pos.
			const int32_t frac_q15 = static_cast<int32_t>((pos >> 17) & 0x7FFF);
			const int32_t a = in[idx];
			const int32_t b = in[idx + 1];
			const int32_t scaled = (b - a) * frac_q15 + (1 << 14);
			out[i] = static_cast<int16_t>(a + (scaled >> 15));
		}
		pos += step;
	}
}

static inline void cubic_into_core(const int16_t* in, int32_t inN,
	int16_t* out, int32_t outN)
{
	if (inN <= 0 || outN <= 0) return;

	if (inN == 1) { std::fill(out, out + outN, in[0]); return; }
	if (outN == 1) { out[0] = in[0]; return; }

	const double scale = static_cast<double>(inN - 1) / static_cast<double>(outN - 1);

	for (int32_t i = 0; i < outN; ++i) {
		const double src_pos = static_cast<double>(i) * scale;
		int32_t idx = static_cast<int32_t>(std::floor(src_pos));
		double  frac = src_pos - static_cast<double>(idx);

		if (idx >= inN - 1) { idx = inN - 2; frac = 1.0; }

		const double p0 = static_cast<double>(sample_at_safe_i16(in, inN, idx - 1));
		const double p1 = static_cast<double>(sample_at_safe_i16(in, inN, idx + 0));
		const double p2 = static_cast<double>(sample_at_safe_i16(in, inN, idx + 1));
		const double p3 = static_cast<double>(sample_at_safe_i16(in, inN, idx + 2));

		const double y = catmull_rom_scalar(p0, p1, p2, p3, frac);
		out[i] = saturate_i16(static_cast<int32_t>(std::llround(y)));
	}
}

// =========================== Non-allocating wrappers ==========================

void linear_interpolation_16_into(const int16_t* input_data,
	int32_t input_samples,
	int16_t* output_data,
	int32_t output_samples)
{
	if (!input_data || !output_data || input_samples <= 0 || output_samples <= 0) return;
	linear_into_core(input_data, input_samples, output_data, output_samples);
}

void cubic_interpolation_16_into(const int16_t* input_data,
	int32_t input_samples,
	int16_t* output_data,
	int32_t output_samples)
{
	if (!input_data || !output_data || input_samples <= 0 || output_samples <= 0) return;
	cubic_into_core(input_data, input_samples, output_data, output_samples);
}

// =================== Allocating resamplers ====================

void linear_interpolation_16(const int16_t* input_data,
	int32_t input_samples,
	int16_t** output_data,
	int32_t* output_samples,
	float ratio)
{
	if (!output_data || !output_samples || !input_data || input_samples <= 0 || ratio <= 0.0f) {
		if (output_data)    *output_data = nullptr;
		if (output_samples) *output_samples = 0;
		return;
	}

	int32_t outN = static_cast<int32_t>(
		std::floor(static_cast<double>(input_samples) * static_cast<double>(ratio)));
	if (outN < 1) outN = 1;

	if (*output_data && *output_samples != outN) {
		delete[] * output_data;
		*output_data = nullptr;
	}
	if (!*output_data) {
		*output_data = new int16_t[outN];
	}
	*output_samples = outN;

	linear_into_core(input_data, input_samples, *output_data, outN);
}

void cubic_interpolation_16(const int16_t* input_data,
	int32_t input_samples,
	int16_t** output_data,
	int32_t* output_samples,
	float ratio)
{
	if (!output_data || !output_samples || !input_data || input_samples <= 0 || ratio <= 0.0f) {
		if (output_data)    *output_data = nullptr;
		if (output_samples) *output_samples = 0;
		return;
	}

	int32_t outN = static_cast<int32_t>(
		std::floor(static_cast<double>(input_samples) * static_cast<double>(ratio)));
	if (outN < 1) outN = 1;

	if (*output_data && *output_samples != outN) {
		delete[] * output_data;
		*output_data = nullptr;
	}
	if (!*output_data) {
		*output_data = new int16_t[outN];
	}
	*output_samples = outN;

	cubic_into_core(input_data, input_samples, *output_data, outN);
}

// ============================ 8-bit  ==============================

void linear_interpolation_8(const uint8_t* input,
	uint8_t* output,
	int input_size,
	int output_size)
{
	if (!input || !output || input_size <= 0 || output_size <= 0) return;

	if (input_size == 1) { std::fill(output, output + output_size, input[0]); return; }
	if (output_size == 1) { output[0] = input[0]; return; }

	// 32.32 fixed-point position; see linear_into_core for the rationale.
	// Interpolating between two uint8 values produces a value in [0, 255],
	// so no clamping is needed; rounding is half-LSB-up via the +(1<<14)
	// offset before the Q15 shift.
	const uint64_t step = (static_cast<uint64_t>(input_size - 1) << 32)
	                      / static_cast<uint64_t>(output_size - 1);
	uint64_t pos = 0;

	const int last_idx = input_size - 1;
	for (int i = 0; i < output_size; ++i) {
		const int idx = static_cast<int>(pos >> 32);
		if (idx >= last_idx) {
			output[i] = input[last_idx];
		} else {
			const int32_t frac_q15 = static_cast<int32_t>((pos >> 17) & 0x7FFF);
			const int32_t a = input[idx];
			const int32_t b = input[idx + 1];
			const int32_t scaled = (b - a) * frac_q15 + (1 << 14);
			output[i] = static_cast<uint8_t>(a + (scaled >> 15));
		}
		pos += step;
	}
}

// ============================ Optional postfilter =============================

void lowpass_postfilter_16(int16_t* data, int32_t samples)
{
	if (!data || samples <= 4) return;

	int16_t* temp = new int16_t[samples];

	for (int32_t i = 0; i < samples; ++i) {
		const int32_t s0 = data[(i - 2 < 0) ? 0 : i - 2];
		const int32_t s1 = data[(i - 1 < 0) ? 0 : i - 1];
		const int32_t s2 = data[i];
		const int32_t s3 = data[(i + 1 >= samples) ? samples - 1 : i + 1];
		const int32_t s4 = data[(i + 2 >= samples) ? samples - 1 : i + 2];

		const int32_t num = (-s0) + (4 * s1) + (6 * s2) + (4 * s3) - s4;
		const int32_t y = static_cast<int32_t>(
			std::lrint(static_cast<double>(num) / 12.0));
		temp[i] = saturate_i16(y);
	}

	std::copy(temp, temp + samples, data);
	delete[] temp;
}

//
// WAV Filters
//

void highPassFilter(std::vector<int16_t>& audioSample, float cutoffFreq, float sampleRate) {
	if (audioSample.empty()) return;

	float RC = 1.0f / (cutoffFreq * 2.0f * static_cast<float>(M_PI));
	float dt = 1.0f / sampleRate;
	float alpha = RC / (RC + dt);

	int16_t previousSample = audioSample[0];
	int16_t previousFilteredSample = audioSample[0];

	for (size_t i = 1; i < audioSample.size(); ++i) {
		int16_t currentSample = audioSample[i];
		audioSample[i] = static_cast<int16_t>(alpha * (previousFilteredSample + currentSample - previousSample));
		previousFilteredSample = audioSample[i];
		previousSample = currentSample;
	}
}

void lowPassFilter(std::vector<int16_t>& audioSample, float cutoffFreq, float sampleRate) {
	if (audioSample.empty()) return;

	float RC = 1.0f / (cutoffFreq * 2.0f * static_cast<float>(M_PI));
	float dt = 1.0f / sampleRate;
	float alpha = dt / (RC + dt);

	int16_t previousSample = audioSample[0];

	for (size_t i = 1; i < audioSample.size(); ++i) {
		audioSample[i] = static_cast<int16_t>(previousSample + alpha * (audioSample[i] - previousSample));
		previousSample = audioSample[i];
	}
}

void design_biquad_lowpass(float fs, float fc, float Q, float& b0, float& b1, float& b2, float& a1, float& a2)
{
	const float w0 = 2.0f * float(M_PI) * fc / fs;
	const float cosw = std::cos(w0);
	const float sinw = std::sin(w0);
	const float alpha = sinw / (2.0f * Q);

	float b0u = (1.0f - cosw) * 0.5f;
	float b1u = 1.0f - cosw;
	float b2u = (1.0f - cosw) * 0.5f;
	float a0u = 1.0f + alpha;
	float a1u = -2.0f * cosw;
	float a2u = 1.0f - alpha;

	b0 = b0u / a0u;
	b1 = b1u / a0u;
	b2 = b2u / a0u;
	a1 = a1u / a0u;
	a2 = a2u / a0u;
}

void biquad_lowpass_inplace_i16(int16_t* x, int n, float fs, float fc, float Q, int passes)
{
	if (!x || n <= 2 || fc <= 0.0f || fs <= 0.0f) return;
	float b0, b1, b2, a1, a2;
	design_biquad_lowpass(fs, fc, Q, b0, b1, b2, a1, a2);

	for (int p = 0; p < passes; ++p)
	{
		float x1 = 0.0f, x2 = 0.0f;
		float y1 = 0.0f, y2 = 0.0f;

		for (int i = 0; i < n; ++i)
		{
			const float xf = (float)x[i];
			const float y = b0 * xf + b1 * x1 + b2 * x2 - a1 * y1 - a2 * y2;

			x2 = x1; x1 = xf;
			y2 = y1; y1 = y;

			int v = (int)std::lrintf(y);
			x[i] = (int16_t)std::clamp(v, -32768, 32767);
		}
	}
}

// WAV SWEEP FUNCTIONS

// --------------------------- Internal Types ----------------------------------

namespace {
	enum class Param : uint8_t { Volume = 0, Pan = 1, Freq = 2 };

	struct Key {
		int voice = -1;
		Param param = Param::Volume;

		bool operator==(const Key& o) const noexcept {
			return voice == o.voice && param == o.param;
		}
	};

	struct KeyHash {
		std::size_t operator()(const Key& k) const noexcept {
			return (static_cast<std::size_t>(k.voice) << 2)
				^ static_cast<std::size_t>(static_cast<uint8_t>(k.param));
		}
	};

	struct Sweep {
		int   voice = -1;
		Param param = Param::Volume;
		int   start = 0;
		int   end = 0;
		int   duration_ms = 0;
		std::chrono::steady_clock::time_point t0;
	};

	constexpr int kTickMs = 1;
	std::atomic<bool> g_started{ false };
	std::atomic<bool> g_stop{ false };
	std::thread g_worker;

	std::mutex g_mtx;
	std::condition_variable g_cv;

	std::unordered_map<Key, Sweep, KeyHash> g_sweeps;
	std::unordered_map<int, int> g_lastFreqHz;

	void worker_loop();
	void ensure_started();
	int  clamp_int(int v, int lo, int hi) { return (v < lo) ? lo : (v > hi) ? hi : v; }

	int get_current_value(int voice, Param p)
	{
		switch (p) {
		case Param::Volume: return clamp_int(sample_get_volume(voice), 0, 255);
		case Param::Pan:    return clamp_int(sample_get_pan(voice), 0, 255);
		case Param::Freq: {
			// g_lastFreqHz is written by the worker thread under g_mtx; this
			// runs on the caller's thread (start_sweep, before it takes the
			// lock), so the lookup must lock too or it races a rehash.
			{
				std::lock_guard<std::mutex> lk(g_mtx);
				auto it = g_lastFreqHz.find(voice);
				if (it != g_lastFreqHz.end()) return it->second;
			}
			int base = sample_get_freq(voice);
			return (base > 0) ? base : 0;
		}
		}
		return 0;
	}

	void apply_value(int voice, Param p, int v)
	{
		switch (p) {
		case Param::Volume:
			sample_set_volume(voice, clamp_int(v, 0, 255));
			break;
		case Param::Pan:
			sample_set_pan(voice, clamp_int(v, 0, 255));
			break;
		case Param::Freq:
			if (v < 1) v = 1;
			sample_set_freq(voice, v);
			{
				std::lock_guard<std::mutex> lk(g_mtx);
				g_lastFreqHz[voice] = v;
			}
			break;
		}
	}

	void ensure_started()
	{
		bool expected = false;
		if (g_started.compare_exchange_strong(expected, true)) {
			g_stop = false;
			g_worker = std::thread(worker_loop);

			std::atexit([] {
				try { wavsweep_shutdown(); }
				catch (...) {}
				});
		}
	}

	void worker_loop()
	{
		LOG_INFO("wav_sweep: worker thread started");

		std::unique_lock<std::mutex> lk(g_mtx);

		while (!g_stop.load(std::memory_order_relaxed)) {
			if (g_sweeps.empty()) {
				// Idle: sleep until a sweep is started (start_sweep notifies
				// after inserting) or shutdown is requested, instead of
				// spinning the 1 ms tick forever with nothing to do.
				g_cv.wait(lk, [] {
					return g_stop.load(std::memory_order_relaxed) || !g_sweeps.empty();
					});
			}
			else {
				g_cv.wait_for(lk, std::chrono::milliseconds(kTickMs),
					[] { return g_stop.load(std::memory_order_relaxed); });
			}
			if (g_stop.load(std::memory_order_relaxed))
				break;

			const auto now = std::chrono::steady_clock::now();
			std::vector<Sweep> ops;
			ops.reserve(g_sweeps.size());

			for (auto it = g_sweeps.begin(); it != g_sweeps.end(); ) {
				Sweep& s = it->second;

				const int64_t elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(now - s.t0).count();
				const double  T = (s.duration_ms <= 0) ? 1.0 : std::clamp(elapsed / static_cast<double>(s.duration_ms), 0.0, 1.0);

				const double cur = s.start + (s.end - s.start) * T;
				const int    ival = static_cast<int>(std::lround(cur));

				ops.push_back({ s.voice, s.param, ival, ival, 0, s.t0 });

				if (T >= 1.0) {
					it = g_sweeps.erase(it);
				}
				else {
					++it;
				}
			}

			lk.unlock();
			for (const auto& op : ops) {
				apply_value(op.voice, op.param, op.start);
			}
			lk.lock();
		}

		LOG_INFO("wav_sweep: worker thread exiting");
	}
} // anonymous namespace

// --------------------------- Public API --------------------------------------

void wavsweep_init()
{
	ensure_started();
}

void wavsweep_shutdown()
{
	if (!g_started.load()) return;

	g_stop = true;
	g_cv.notify_all();
	if (g_worker.joinable())
		g_worker.join();

	std::lock_guard<std::mutex> lk(g_mtx);
	g_sweeps.clear();
	g_lastFreqHz.clear();
	g_started = false;
}

static void start_sweep(int voice, Param param, int time_ms, int end_value)
{
	ensure_started();

	if (time_ms <= 0) {
		apply_value(voice, param, end_value);
		return;
	}

	Sweep s;
	s.voice = voice;
	s.param = param;
	s.duration_ms = time_ms;
	s.end = end_value;
	s.t0 = std::chrono::steady_clock::now();
	s.start = get_current_value(voice, param);

	{
		std::lock_guard<std::mutex> lk(g_mtx);
		g_sweeps[{voice, param}] = s;
	}

	g_cv.notify_one();
}

void mixer_ramp_volume(int voice, int time_ms, int endvol)
{
	endvol = clamp_int(endvol, 0, 255);
	start_sweep(voice, Param::Volume, time_ms, endvol);
}

void mixer_sweep_frequency(int voice, int time_ms, int endfreq)
{
	if (endfreq < 1) endfreq = 1;
	start_sweep(voice, Param::Freq, time_ms, endfreq);
}

void mixer_sweep_pan(int voice, int time_ms, int endpan)
{
	endpan = clamp_int(endpan, 0, 255);
	start_sweep(voice, Param::Pan, time_ms, endpan);
}
