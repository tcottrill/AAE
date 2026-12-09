//==============================================================================
// mixer.h -- Usage Guide & API Reference 
//==============================================================================
//
// OVERVIEW
// --------
// Audio engine providing two playback paths. The OS-level engine is
// abstracted behind IAudioBackend (audio_backend.h). Windows selects XAudio2
// or WASAPI at startup. Linux uses its PipeWire/ALSA backend.
//
//   1. VOICE PATH (per-channel playback via IAudioBackend)
//      One backend voice (opaque VoiceHandle) per channel. Best for one-shot
//      sound effects and looping samples where the backend handles mixing
//      and pitch natively. Supports real-time volume, pan, and frequency
//      ratio changes.
//
//   2. SOFTWARE MIXER PATH (frame-locked mixing)
//      All active channels are software-mixed into a single interleaved S16
//      stereo buffer each frame, then submitted to the backend. Best for
//      emulator-generated audio, streaming PCM, and scenarios requiring
//      sample-level control. Supports 8-bit and 16-bit mono/stereo sources.
//
// Both paths share the same CHANNEL and SAMPLE structures, volume/pan curves,
// and sample registry. Choose the path at playback time -- a sample loaded
// once can be played on either path.
//
// Output: the backend submits interleaved 16-bit stereo PCM via a ring of
// NUM_BUFFERS (5) submission buffers. Buffer size is rate/fps frames.
//
//
// QUICK START
// -----------
//   #include "mixer.h"
//
//   // At startup (after your main window / message loop is ready):
//   mixer_init(44100, 60);                      // 44.1 kHz, 60 fps
//
//   // Load a sample from a memory buffer (caller does file I/O):
//   std::vector<uint8_t> wav = read_file("shoot.wav");
//   int snd = load_sample_from_buffer(wav.data(), wav.size(), "shoot");
//
//   // --- Voice path (per-channel playback via IAudioBackend) ---
//   sample_start(0, snd, 0);                    // channel 0, no loop
//   sample_set_volume(0, 200);                   // 0..255
//   sample_set_pan(0, 64);                       // pan left (0=full L, 128=center, 255=full R)
//   sample_set_freq(0, 22050);                   // pitch shift via frequency ratio
//   if (!sample_playing(0)) { /* done */ }
//   sample_stop(0);                              // immediate stop
//   sample_end(0);                               // exit loop gracefully (plays to end)
//
//   // --- Software mixer path (mixed each frame) ---
//   sample_start_mixer(1, snd, 1);              // channel 1, looping
//   // ... each frame:
//   mixer_update();                              // signals audio thread to mix & submit
//   // ...
//   sample_stop_mixer(1);                        // stop and remove from mix list
//
//   // --- Streaming (live / generated audio) ---
//   stream_start(2, 0, 16, 60, true);           // ch 2, 16-bit, 60fps, stereo
//   // each frame:
//   short pcm[735 * 2];                          // 44100/60 = 735 frames, stereo
//   generate_audio(pcm);
//   stream_update(2, pcm);
//   mixer_update();
//   // ...
//   stream_stop(2, 0);
//
//   // At shutdown:
//   mixer_end();
//
//
// CHANNEL / SAMPLE LIMITS
// -----------------------
//   MAX_CHANNELS  = 20    (fixed array, indices 0..19)
//   MAX_SOUNDS    = 255   (soft limit on sample registry)
//   NUM_BUFFERS   = 5     (backend ring buffer depth)
//
// Channels are identified by integer index (0..MAX_CHANNELS-1). Each channel
// can be used for voice path OR software mixer path, but not both at once.
// Samples are identified by a monotonically increasing ID returned from
// load_sample_from_buffer() or create_sample().
//
//
// SAMPLE LOADING
// --------------
//   int load_sample_from_buffer(data, size, name, force_resample=true)
//       Load a WAV from a raw memory buffer. The caller reads the file.
//       Supports 8-bit and 16-bit PCM WAV. If force_resample is true (default),
//       the sample is resampled to the system output rate on load (cubic for
//       16-bit, linear for 8-bit). Returns sample ID >= 0, or -1 on failure.
//       On WAV parse failure, falls back to a built-in error.wav beep.
//
//   int create_sample(bits, is_stereo, freq, len_frames, name)
//       Allocate an empty sample buffer for generated/streaming audio.
//       Returns sample ID. Used internally by stream_start().
//
//   int mixer_upload_sample16(samplenum, pcm, frames, freq, stereo=false)
//       Replace a sample's PCM data in-place. Useful for procedurally
//       generated waveforms. Returns 0 on success.
//
//   bool save_sample_to_buffer(samplenum, out_buffer)
//       Export a loaded sample as a standard WAV into a std::vector<uint8_t>.
//       The caller writes the buffer to disk.
//
//   void sample_remove(samplenum)
//       Drop a sample from the registry. If any channel is still playing it,
//       the SAMPLE memory stays alive (pinned by CHANNEL::playing_sample)
//       until that channel stops/finishes. After remove, the sample ID
//       cannot be reused -- load a new buffer to get a fresh ID.
//
//
// VOICE PATH PLAYBACK
// -------------------
//   void sample_start(chanid, samplenum, loop)
//       Create a backend voice (VoiceHandle) on the channel via
//       IAudioBackend::VoiceCreate, submit the sample buffer, and start
//       playback. loop=1 for infinite looping (backend-defined, e.g.
//       XAUDIO2_LOOP_INFINITE on XAudio2Backend), 0 for one-shot. Destroys
//       any existing voice on that channel first. Initializes volume=255,
//       pan=128 (center), freq=sample's native rate. Max frequency ratio is
//       8.0 (supports extreme pitch shifts).
//
//   void sample_stop(chanid)
//       Immediate stop -- flushes buffers, resets state.
//
//   void sample_end(chanid)
//       Graceful loop exit -- calls IAudioBackend::VoiceExitLoop so the
//       current buffer plays to completion, then the voice stops naturally.
//
//   int  sample_playing(chanid)
//       Returns 1 if playing, 0 if stopped. For voice-path channels, queries
//       IAudioBackend::VoiceBuffersQueued to detect one-shot completion.
//
//
// SOFTWARE MIXER PATH
// -------------------
//   void sample_start_mixer(chanid, samplenum, loop)
//       Add channel to the software mix list. The channel's loaded sample
//       will be mixed into the output buffer each frame during mixer_update().
//
//   void sample_stop_mixer(chanid)
//       Remove from mix list, reset position.
//
//   void sample_end_mixer(chanid)
//       Graceful release: clears the loop flag AND fades the channel to
//       silence over ~30 ms (2 frames at 60fps), stopping it the moment it
//       reaches zero. Kills the click a looped sample makes when it stops at
//       a non-zero amplitude. The channel's set volume is untouched -- the
//       next start plays at the configured level.
//
//   void sample_set_position(chanid, pos_frames)
//       Seek the channel's playback position (in frames). Software-mixer
//       path only -- logs an error and no-ops on voice-path channels.
//
//   int  sample_get_position(chanid)
//       Current playback position in frames.
//
// Mono sources are centered (pan ignored). Stereo sources use equal-power
// panning. The mixer accumulates in int32 and applies tanh soft clipping
// per sample to avoid pumping artifacts.
//
//
// STREAMING
// ---------
//   void stream_start(chanid, stream, bits, frame_rate)           // mono
//   void stream_start(chanid, stream, bits, frame_rate, stereo)   // mono or stereo
//       Allocate a frame-sized sample buffer and add to the mix list.
//       The buffer holds exactly (SYS_FREQ / frame_rate) frames of audio.
//       The 'stream' parameter is currently unused (reserved).
//
//   void stream_update(chanid, short* data)     // 16-bit path
//   void stream_update(chanid, unsigned char*)  // 8-bit path
//       Overwrites the stream's sample buffer with new PCM data. Call once
//       per frame before mixer_update().
//
//   void stream_stop(chanid, stream)
//       Stop streaming and remove from mix list.
//
// Streaming is the primary path for emulator audio -- the emulator generates
// one frame's worth of PCM per tick, calls stream_update(), then mixer_update()
// submits it to XAudio2.
//
//
// VOLUME / PAN / FREQUENCY CONTROL
// ---------------------------------
// All control functions work on both voice-path and software-mixer channels.
//
//   void sample_set_volume(chanid, vol)            // vol: 0..255
//   int  sample_get_volume(chanid)                 // returns 0..255
//   void sample_set_volume_percent(chanid, pct)    // pct: 0..100
//   int  sample_get_volume_percent(chanid)         // returns 0..100
//   void sample_set_volume_mixer(chanid, vol)      // legacy alias of sample_set_volume
//       Per-channel volume is LINEAR: gain = vol/255 (VolumeByteToLinear()).
//       Only the user-facing levels (master, SAMPLE/CHIP group knobs)
//       use the squared taper gain = x*x (VolumeNormalizedToLinear()).
//       For voice-path channels, also updates the backend voice gain via
//       IAudioBackend::VoiceSetVolume.
//
//       get_volume() returns the stored byte, so set(X) -> get() == X. The
//       sweep system (mixer_ramp_volume) reads back through get_volume() and
//       interpolates on the byte scale, independent of group volume.
//
//   void sample_set_pan(chanid, pan)        // pan: 0..255, 128=center
//   int  sample_get_pan(chanid)             // returns 0..255
//       Constant-power panning: L=cos(theta), R=sin(theta) where theta = pan/255 * pi/2.
//       Mono voice-path sources ignore pan (always centered).
//       Stereo voice-path sources use a 2x2 output matrix.
//       Software-mixer stereo sources apply pan as L/R balance gains.
//
//   void sample_set_freq(chanid, freq_hz)   // effective playback frequency
//   int  sample_get_freq(chanid)            // returns BASE sample rate, not current
//       Voice-path channels: calls IAudioBackend::VoiceSetFrequencyRatio with
//       ratio = freq / base_rate (both backends clamp it to 0.0005..8.0).
//       Software-mixer channels: sets the channel's step_q32 so the mix loop
//       resamples freq -> output rate (freq source frames per output second).
//       NOTE: Does not update the stored frequency field, so get_freq() returns
//       the original sample rate, not the currently-applied rate. The sweep system
//       maintains its own last-known frequency via g_lastFreqHz.
//
//
// VOLUME CONVERSION HELPERS
// -------------------------
//   VolumeByteToLinear(int 0..255) -> float   // per-channel byte -> linear gain (v/255)
//   VolumeKnobByteToLinear(int 0..255) -> float // user knob byte -> squared taper (x*x)
//   VolumePercentToLinear(int 0..100) -> float // 0..100% user knob -> squared taper (x*x)
//   Volume255ToPercent(int 0..255) -> int      // 0..255 -> 0..100 (rounded)
//   VolPercentToByte(int 0..100) -> int        // 0..100 -> 0..255 (rounded)
//   VolByteToPercent(int 0..255) -> int        // 0..255 -> 0..100 (rounded)
//
// Usage patterns:
//   sample_set_volume(ch, vol255);              // if you have 0..255 directly
//   sample_set_volume(ch, VolPercentToByte(pct)); // if a UI gives 0..100
//
//
// MASTER VOLUME
// -------------
//   void  mixer_set_master_volume(int percent)        // 0..100
//   float mixer_get_master_volume()                   // returns raw backend linear gain
//   int   mixer_get_master_volume_percent()           // returns last-set percent (0..100, exact)
//   void  mixer_set_master_volume_255(int v)          // convenience: 0..255 -> percent
//
// Master volume is applied on the backend's mastering voice
// (IAudioBackend::SetMasterVolume). Default is 80% on the squared taper
// (0.64 linear, ~-3.9 dB) set during mixer_init. While pause_audio() holds
// the backend muted, mixer_set_master_volume() only records the new level;
// restore_audio() pushes it, and mixer_get_master_volume() reads 0 meanwhile.
//
//
// GROUP VOLUME
// ------------
//   void  mixer_set_group_volume(int group, int vol255)  // MixerGroup, 0..255
//   int   mixer_get_group_volume(int group)
//
// Two user knobs layered over per-channel volume: MIXER_GROUP_SAMPLE for
// sample_start / sample_start_mixer channels and MIXER_GROUP_CHIP for
// stream_start channels. Applied gain = linear(ch.volume) * taper(group)
// [* linear(driver sample volume), SAMPLE group only].
// Reserved ambient channels (17..19) are in no group. See mixer_groups.h.
//   void  mixer_set_driver_sample_volume(int vol255)  // per-game, from the driver
//
// PARAMETER SWEEPS (RAMPS)
// ------------------------
// Time-based linear interpolation of volume, pan, and frequency. Runs on a
// dedicated worker thread with ~1ms tick resolution.
//
//   void mixer_ramp_volume(voice, time_ms, endvol)    // endvol: 0..255
//   void mixer_sweep_frequency(voice, time_ms, endfreq) // endfreq: Hz
//   void mixer_sweep_pan(voice, time_ms, endpan)      // endpan: 0..255
//
//   void wavsweep_init()       // auto-called by sweep functions; explicit call optional
//   void wavsweep_shutdown()   // stops worker; also registered with atexit()
//
// If time_ms <= 0, the target value is applied immediately (no sweep).
// Up to one sweep per (voice, parameter) pair can be active; starting a new
// sweep on the same voice+param replaces the old one.
//
// NOTE: Frequency sweeps go through sample_set_freq, so they work on both
// voice-path and software-mixer channels.
//
//
// PAUSE / RESUME
// --------------
//   void pause_audio()         // mutes the backend, freezes software mixer
//   void restore_audio()       // pushes the current master level (changes made
//                              // while paused apply here), resumes mixing
//
//
// RESAMPLING
// ----------
// Load-time and utility resamplers. These operate on SAMPLE structs or raw
// PCM buffers. For interleaved stereo, channels are deinterleaved, resampled
// independently, and re-interleaved.
//
//   void resample_wav_8(SAMPLE*, new_freq)
//       Linear interpolation for 8-bit unsigned PCM.
//
//   void resample_wav_16(SAMPLE*, new_freq, use_cubic=true)
//       Catmull-Rom cubic (default) or linear for 16-bit signed PCM.
//
// Non-allocating variants (caller provides output buffer):
//   void linear_interpolation_16_into(in, inN, out, outN)
//   void cubic_interpolation_16_into(in, inN, out, outN)
//   void linear_interpolation_8(in, out, inN, outN)
//
// Allocating variants (allocates with new[], caller must delete[]):
//   void linear_interpolation_16(in, inN, &out, &outN, ratio)
//   void cubic_interpolation_16(in, inN, &out, &outN, ratio)
//
// All 16-bit resamplers use endpoint-aligned mapping and clamp to int16 range.
// NOTE: These operate on a single PCM stream (mono or deinterleaved channel).
// For interleaved stereo, resample L and R channels separately.
//
//
// DSP / FILTERS
// -------------
//   void adjust_volume_dB(int16_t* samples, n, dB)
//       In-place gain adjustment by dB amount. Clamps to int16.
//
//   void lowpass_postfilter_16(int16_t* data, n)
//       Light 5-tap FIR (anti-imaging after upsampling). In-place.
//
//   void highPassFilter(vector<int16_t>&, cutoffHz, sampleRate)
//   void lowPassFilter(vector<int16_t>&, cutoffHz, sampleRate)
//       Simple 1-pole RC filters. In-place on std::vector.
//
//   void design_biquad_lowpass(fs, fc, Q, &b0, &b1, &b2, &a1, &a2)
//       Compute 2nd-order Butterworth lowpass coefficients (bilinear transform).
//
//   void biquad_lowpass_inplace_i16(int16_t*, n, fs, fc, Q=0.707, passes=1)
//       Apply biquad lowpass in-place on int16 buffer. Multiple passes for
//       steeper rolloff.
//
//   int mixer_add_sub_octave(samplenum, cutoff_hz, gain_db)
//       Bass-reinforce a loaded sample in place: layer an octave-down copy
//       under the original, low-passed to pure sub. See declaration below.
//
//
// UTILITY FUNCTIONS
// -----------------
//   int  nameToNum(const string& name)    // sample name -> sample ID (-1 if not found)
//   string numToName(int num)             // sample ID -> sample name ("" if not found)
//   int  snumlookup(int snum)             // sample ID -> index in lsamples vector
//   unsigned char Make8bit(int16_t s)     // 16-bit signed -> 8-bit unsigned
//   short Make16bit(uint8_t s)            // 8-bit unsigned -> 16-bit signed
//   void  samples_stop_all()              // stop all channels (voice + mixer), clear mix list
//   double dBToAmplitude(double dB)       // dB -> linear amplitude
//
//
// STREAMING BACKEND
// -----------------
// The OS-level audio output is abstracted behind IAudioBackend (see
// xaudio2_backend.h). The mixer holds a unique_ptr<IAudioBackend> internally
// and routes both the per-frame mix submission AND the per-channel voice
// path (sample_start / sample_stop / etc., via the Voice* methods) through
// it -- mixer.cpp never touches a concrete backend type directly.
// Windows has XAudio2Backend and WasapiBackend; Linux has its PipeWire/ALSA
// backend. Callers do not change with the backend.
//
//   int WavLoadFileInternal(buffer, size, SAMPLE*)
//       Parse WAV from memory into a SAMPLE struct. Returns 1 on success.
//
//
// THREADING MODEL
// ---------------
// The mixer uses a dedicated audio worker thread:
//
//   Main thread calls mixer_update()
//     -> sets audioThreadRun flag, signals condition variable
//   Audio thread wakes
//     -> calls mixer_update_internal() (locks audioMutex, mixes, submits)
//     -> clears audioThreadRun, waits for next signal
//
// The main thread MUST NOT call mixer_update_internal() directly.
// All sample/channel manipulation functions acquire audioMutex internally.
//
// The sweep system runs a separate worker thread (1ms tick) that calls
// sample_set_volume/pan/freq on behalf of active sweeps.
//
// Watchdog: the audio thread logs warnings if >1 frame queued (main thread
// too fast) or if >50ms between signals (main thread stalled). The thread
// also logs if mixer_update_internal() takes >2ms.
//
//
// WIN7 COMPATIBILITY
// ------------------
// This header is platform-neutral and carries no WIN7BUILD-dependent code.
// WIN7BUILD only affects XAudio2Backend's own include/link choice (see
// xaudio2_backend.h): default build uses the Windows SDK's <xaudio2.h> +
// system xaudio2.lib (Win8/10/11); WIN7BUILD switches to <xaudio2redist.h> +
// xaudio2_9redist.lib (NuGet package), which carries the XAudio2.9
// runtime for Windows 7 / early Windows 10.
//
//
// OPTIONAL FEATURES
// -----------------
// #define USE_VUMETER before including mixer.h to enable VU meters:
//   void mixer_get_vu(float* left, float* right)  // 0..1 peak levels
//   void mixer_reset_vu()
//
// OGG and MP3 loading: put stb_vorbis.h/.c and minimp3.h/minimp3_ex.h on the
// include path (and stb_vorbis.c in the build); mixer.cpp then enables them.
// AUDIO_NO_OGG / AUDIO_NO_MP3 leave one out. Without the files: WAV only.
//
//
// INIT / SHUTDOWN SEQUENCE
// ------------------------
//   mixer_init(rate, fps)   -- Initializes the audio backend (IAudioBackend::Init;
//                              XAudio2Backend today), allocates buffers, starts
//                              audio thread. Returns 1 on success, 0 on failure.
//                              Safe to call only once; logs error if already active.
//   mixer_end()             -- Signals audio thread exit, joins thread, destroys
//                              backend resources, frees all samples. Safe to call
//                              if not active (no-ops). Resets sound_id so next
//                              session starts with fresh sample IDs.
//   wavsweep_shutdown()     -- Stops sweep worker. Also auto-registered with atexit().
//
//
// DEPENDENCIES
// ------------
// mixer.h itself is platform-neutral: no Windows or XAudio2 headers, no
// HRESULT/BYTE/DWORD/IXAudio2*/WAVEFORMATEX. The concrete backend is where
// platform headers live:
//   XAudio2Backend (xaudio2_backend.h/.cpp):
//       Windows headers: <windows.h>
//       XAudio2:         <xaudio2.h> (default) or <xaudio2redist.h> (WIN7BUILD)
//       Link libraries:  xaudio2.lib (default) or xaudio2_9redist.lib (WIN7BUILD)
// Project headers:  "error_wav.h", "sys_log.h"
// C++ standard:     C++17 (scoped_lock, shared_ptr, optional, clamp)
//
// LICENSE: GPL-3.0-or-later -- Copyright (C) 2022-2025 Tim Cottrill
//
//==============================================================================

// Note for ME: This is the FULL INTEGER version of this code
// 1/xx/26 Changed to Buffer-based I/O version - no direct file dependencies for portability.
// 2/15/26 Fixed sample_playing return value: brute force, revisit to streamline.
#pragma once

#ifndef MIXER_H
#define MIXER_H

#include <string>
#include <cstdint>
#include <memory>
#include <vector>
#include <thread>
#include <condition_variable>
#include <atomic>
#include <algorithm>
#include <cmath>


// Convert legacy 0..255 values to 0..100 percent (rounded).
static inline int Volume255ToPercent(int v255)
{
	v255 = std::clamp(v255, 0, 255);
	// +127 for rounding when dividing by 255
	return (v255 * 100 + 127) / 255;
}

// User-facing audio taper. Takes a normalized 0..1 knob position and returns
// linear gain = x*x (squared audio taper). Used for the user's levels only:
// master volume percent and the SAMPLE / CHIP group knobs. Per-channel values (chip mixing levels, sample volumes) are NOT
// tapered; see VolumeByteToLinear, which is linear.
//
//   0.00 -> 0 (exactly silent)
//   0.50 -> 0.25 (-12 dB)
//   1.00 -> 1 (bit-exact unity)
static inline float VolumeNormalizedToLinear(float x) noexcept
{
	x = std::clamp(x, 0.0f, 1.0f);
	return x * x;
}

static inline float VolumePercentToLinear(int percent) noexcept
{
	percent = std::clamp(percent, 0, 100);
	return VolumeNormalizedToLinear(percent / 100.0f);
}

// Enum for sound state
enum class SoundState {
	Null,
	Loaded,
	Playing,
	Stopped,
	PCM,
	Stream
};

struct SAMPLE; // fwd decl for playing_sample
struct VoiceHandle; // opaque; owned by the audio backend (see xaudio2_backend.h)

// Represents a playback channel
struct CHANNEL {
	VoiceHandle* voice = nullptr;   // opaque; owned by the audio backend
	SoundState state = SoundState::Stopped;
	// Software-mixer playback position, in 32.32 fixed-point FRAMES (not interleaved samples).
	// idx = pos_q32 >> 32 selects the source frame; the low 32 bits are the fractional offset
	// used for linear interpolation between adjacent frames.
	uint64_t pos_q32 = 0;
	// 32.32 fixed-point source-frames-per-output-frame. Default 1<<32 = native rate (no
	// rate conversion). Set by stream_set_native_rate or sample_set_freq on mixer channels.
	uint64_t step_q32 = (1ull << 32);
	int loaded_sample_num = -1;
	int id = 0;
	int looping = 0;
	double vol = 1.0;
	int stream_type = 0;
	bool isPlaying = false;
	int frequency = 0;
	int volume = 255;
	int pan = 128;
	// Group volume membership (see mixer_groups.h). Assigned by the start
	// function: stream_start -> CHIP, sample_start/sample_start_mixer ->
	// SAMPLE, reserved ambient channels -> NONE. Multiplies into ch.vol.
	int group = 0;   // MixerGroup; 0 == MIXER_GROUP_NONE
	std::shared_ptr<SAMPLE> playing_sample;     // pins SAMPLE memory while live; survives sample_remove

	// Positional audio (voice path only). When is_positional is true, the per-
	// frame positional update recomputes the X3DAudio output matrix from
	// (world_x, world_y) against the current listener. sample_set_pan is
	// ignored on positional voices.
	bool is_positional = false;
	float world_x = 0.0f;
	float world_y = 0.0f;
};

// Platform-neutral replacement for WAVEFORMATEX. Field semantics are
// identical; only the spelling changes, so a backend converts by field copy.
// All seven members are used by mixer.cpp - do not trim this struct.
struct WaveFormat {
	uint16_t format_tag    = 1;   // AAE_WAVE_FORMAT_PCM
	uint16_t channels      = 0;
	uint32_t rate          = 0;   // samples per second   (was nSamplesPerSec)
	uint32_t avg_bytes_sec = 0;   //                      (was nAvgBytesPerSec)
	uint16_t block_align   = 0;   //                      (was nBlockAlign)
	uint16_t bits          = 0;   // bits per sample      (was wBitsPerSample)
	uint16_t cb_size       = 0;   // 0 for PCM
};

// Mirrors WAVE_FORMAT_PCM from <mmreg.h> so mixer.h needs no Windows header.
#define AAE_WAVE_FORMAT_PCM 1

// Represents a loaded audio sample
struct SAMPLE {
	WaveFormat fx = {};

	uint32_t sampleCount = 0;
	uint32_t dataSize = 0;
	SoundState state = SoundState::Null;
	int num = -1;
	std::string name;

	std::unique_ptr<uint8_t[]> data8;    // 8-bit PCM data
	std::unique_ptr<int16_t[]> data16;   // 16-bit PCM data
	void* buffer = nullptr;              // Pointer to active buffer (either data8 or data16)
};
/*
Volume setting notes:
If you already have 0-255:
sample_set_volume(ch, vol255);
If a UI gives 0-100:
sample_set_volume(ch, VolPercentToByte(uiPercent));
*/
// Per-channel byte (0..255) -> LINEAR gain = vol/255. This is the channel's own
// level as a driver or chip emulator set it (sample_set_volume*, chip mixing
// level): no taper. Byte 255 is bit-exact 1.0f, byte 0 is exactly 0.
inline float VolumeByteToLinear(int vol255) noexcept
{
	vol255 = std::clamp(vol255, 0, 255);
	return static_cast<float>(vol255) / 255.0f;
}

// User-facing byte knob (group volume), 0..255 -> gain through
// the squared taper, same as the master volume (255 is bit-exact unity).
inline float VolumeKnobByteToLinear(int vol255) noexcept
{
	vol255 = std::clamp(vol255, 0, 255);
	return VolumeNormalizedToLinear(static_cast<float>(vol255) / 255.0f);
}

// helper to map 0..100 -> 0..255 and forward
inline int VolPercentToByte(int percent) noexcept {
	percent = std::clamp(percent, 0, 100);
	return (percent * 255 + 50) / 100; // round-to-nearest
}

inline int VolByteToPercent(int vol255) noexcept {
	return std::clamp((vol255 * 100 + 127) / 255, 0, 100);
}

//Main Audio Mixer volume controls
float mixer_get_master_volume();             // raw linear gain (XAudio2 value)
int   mixer_get_master_volume_percent();     // last-set percent (0..100), exact
void  mixer_set_master_volume(int volume);
void  sample_set_volume_mixer(int chanid, int volume255); // legacy alias; equivalent to sample_set_volume
// Master volume: 
// Optional convenience wrapper if you want a 0..255 version without touching callers:
inline void mixer_set_master_volume_255(int vol255) {
	const int percent = std::clamp((vol255 * 100 + 127) / 255, 0, 100);
	mixer_set_master_volume(percent);  // existing function
}

// Group volumes (see mixer_groups.h). group is a MixerGroup value; volume255
// is 0..255 through the same squared taper as MAIN VOLUME, 255 = identity.
// Setting a group re-derives the applied gain of every channel in that group
// immediately (voice path and software mixer), so it is safe to drive from a
// menu keypress. The one exception is a software-mixer channel mid
// sample_end_mixer release fade, which finishes fading at its old level.
// Unchanged values are a no-op.
void mixer_set_group_volume(int group, int volume255);
int  mixer_get_group_volume(int group);   // 0..255; 255 for an invalid group

// Per-game sample volume declared by the driver (second argument of
// AAE_DRIVER_SAMPLES, MAME Samplesinterface volume). LINEAR 0..255, multiplied
// into the SAMPLE group only (chips and ambient channels are untouched), and
// independent of per-channel volume so sample_start cannot reset it. Not
// user-visible. mixer_init resets it to 255; the emulator applies the running
// driver's value right after it.
void mixer_set_driver_sample_volume(int volume255);
int  mixer_get_driver_sample_volume();   // 0..255

// Mixer core functions
int mixer_init(int rate, int fps);
// Just signals the audio thread to process
void mixer_update();
// Shutdown
void mixer_end();

// The rate the mixer is ACTUALLY running at, post-negotiation. mixer_init
// follows the device (the ALSA backend asks what the sink natively runs, and
// e.g. an HDMI sink turns a 44100 request into 48000), so the value passed to
// mixer_init is a request, not a guarantee. Anything that sizes buffers or
// computes phase steps from the sample rate must read THIS after mixer_init
// rather than reusing the requested value. Returns 0 before mixer_init.
int mixer_get_output_rate(void);

// -----------------------------------------------------------------------------
// Session WAV capture (-wavwrite). Forwards to the backend, which records the
// FINAL output (voice path + software mix combined) to a 16-bit PCM stereo
// WAV. Start after mixer_init; stop is called automatically by mixer_end.
// Returns false when no backend exists or the backend does not support
// capture (e.g. no sound device, non-XAudio2 backend).
// -----------------------------------------------------------------------------
bool mixer_wavwrite_start(const char* path);
void mixer_wavwrite_stop(void);

// Speaker request for the OUTPUT device, set by the emulator from
// [main] speakers BEFORE mixer_init: 0 = follow the output's reported layout
// (default; the backend fills every speaker), 2 = always stereo, 6 = legacy
// "surround when available" (same as 0); anything else is treated as 0.
// Consumed by both backends at Init (XAudio2: speakers=2 selects STEREO mode). Lives here because the backend already includes mixer.h and must not
// reach into aae-side config.
void mixer_set_speaker_config(int channels);
int  mixer_get_speaker_config(void);

// Matrix surround encode for the stereo output path (see config.h's
// surround_encode). Same plumbing pattern as the speaker config: set by the
// emulator before mixer_init, consumed by the Linux backend at Init (the
// Windows XAudio2 backend has no encode and ignores it).
void mixer_set_surround_encode(int enabled);
int  mixer_get_surround_encode(void);

// [main] hdmi_passthrough: stereo PCM processing for a TV or soundbar
// that does its own surround - mono sources widened, output on FL/FR only (see
// mono_stereo_width.h). NOT Dolby/DTS bitstream passthrough. -1 = auto (on for
// an HDMI PipeWire sink on Linux, an HDMI/DisplayPort or S/PDIF endpoint on
// Windows), 0 = off, 1 = on; anything else means auto. Set by the emulator
// before mixer_init and resolved once by the backend at Init (Windows: SOUNDBAR
// mode in XAudio2Backend::Init).
void mixer_set_hdmi_passthrough(int mode);
int  mixer_get_hdmi_passthrough(void);

// [main] audio_output (config.h): 0 auto, 1 soundbar, 2 surround, 3 stereo.
// Kept here only so the backend can log the raw setting; the emulator has
// already resolved it into speakers / hdmi_passthrough before mixer_init.
void mixer_set_audio_output(int mode);
int  mixer_get_audio_output(void);

// [main] audio_filter (output_tone.h): 0 off, 1 light, 2 warm. LIVE: the
// backend reads it every buffer, so a change is heard immediately.
void mixer_set_output_filter(int preset);
int  mixer_get_output_filter(void);

// Short uppercase description of the active output mode ("SOUNDBAR (HDMI)",
// "5.1 SURROUND (6 CH)", "STEREO", ...). Empty string when no backend is up.
// Pointer is valid until the backend is shut down.
const char* mixer_get_output_mode_description(void);

// Query the output device's actual channel layout (post-init). Useful for
// diagnosing Atmos / surround setups and for sanity-checking that the OS is
// presenting the expected layout to the application.
//   - Channel count: 2 stereo, 6 = 5.1, 8 = 7.1 or Windows Sonic / Atmos.
//   - Channel mask: SPEAKER_xxx bitfield (mmreg.h); 0x63F == KSAUDIO_SPEAKER_7POINT1_SURROUND.
int      mixer_get_output_channels();
uint32_t mixer_get_output_channel_mask();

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
	bool stereo = false);

// -----------------------------------------------------------------------------
// mixer_add_sub_octave
// Bass-reinforce a loaded sample in place: layer an octave-down copy of the
// sample under itself, low-passed to pure sub content, for samples whose low
// end sits above the subwoofer band. Rebuilds the sample at 2x length (both
// layers loop seamlessly), mono 16-bit. Call after the sample loads and
// before anything plays it.
//
// Parameters:
//   samplenum - sample ID (same index sample_start takes)
//   cutoff_hz - low-pass corner for the sub layer (e.g. 70.0f)
//   gain_db   - sub layer level relative to the original (0 = equal)
//
// Returns 0 on success, -1 on failure.
// -----------------------------------------------------------------------------
int mixer_add_sub_octave(int samplenum, float cutoff_hz, float gain_db);

// -----------------------------------------------------------------------------
// Sample loading from memory buffers (no file I/O)
// -----------------------------------------------------------------------------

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
int load_sample_from_buffer(const uint8_t* data, size_t size, const char* name = nullptr, bool force_resample = true);

// As load_sample_from_buffer, plus *decode_failed (may be null) is set true when
// the data was not a decodable WAV and the built-in error.wav was registered in
// its place (the returned id is still valid then).
int load_sample_from_buffer_ex(const uint8_t* data, size_t size, const char* name, bool force_resample, bool* decode_failed);

// -----------------------------------------------------------------------------
// load_silent_sample
// Register a silent placeholder sample (built-in emptywav silence). Call this
// when a game sample file is missing so it still occupies its load-order slot;
// drivers reference samples by hard-coded index, so a skipped sample would
// otherwise shift every later sample and play the wrong sounds.
//
// Returns the new sample ID (>= 0) on success, -1 on failure.
// -----------------------------------------------------------------------------
int load_silent_sample(const char* name = nullptr);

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
bool save_sample_to_buffer(int samplenum, std::vector<uint8_t>& out_buffer);

// Sample playback control
void sample_stop(int chanid);
void sample_start(int chanid, int samplenum, int loop);
void sample_set_position(int chanid, int pos_frames); // software-mixer path; voice path is a no-op
int  sample_get_position(int chanid);                 // returns frames (per-channel sample count)
void sample_set_volume(int chanid, int volume);     // 0..255 (legacy)
int  sample_get_volume(int chanid);                 // 0..255
void sample_set_volume_percent(int chanid, int pct);// 0..100
int  sample_get_volume_percent(int chanid);         // 0..100
void sample_set_freq(int chanid, int freq);
int sample_get_freq(int chanid);
void sample_set_pan(int chanid, int pan);
int sample_get_pan(int chanid);
int sample_playing(int chanid);
void sample_end(int chanid);

// -----------------------------------------------------------------------------
// Positional audio (voice path only, 2D camera-locked)
// -----------------------------------------------------------------------------
// Coordinate system: OpenGL-style. +X right, +Y up. The listener sits at the
// camera with "forward" = screen-up. A source above the camera on screen
// lands in the front speakers; a source below lands in the rear surrounds.
// On stereo endpoints the OS downmixes; on stereo headphones with Windows
// Sonic enabled the spatial cues are HRTF-rendered automatically.

// Update listener (camera) position. Call this whenever the camera moves;
// typically once per frame.
void mixer_set_listener_2d(float x, float y);

// Place a voice-path channel in the world. After this call, the channel's pan
// is driven by X3DAudio instead of sample_set_pan. The matrix is refreshed
// each frame from mixer_update, so it tracks listener and source motion
// automatically (call this whenever the source moves).
// Has no effect on software-mixer-path channels (which stay stereo).
void sample_set_world_position(int chanid, float x, float y);

// Revert a channel to flat pan/volume routing (undoes sample_set_world_position).
void sample_clear_world_position(int chanid);

int nameToNum(const std::string& name);
std::string numToName(int num);
int snumlookup(int snum);

// -----------------------------------------------------------------------------
// Channel allocation
// -----------------------------------------------------------------------------
// Channel layout convention.
//
//   [0, MIXER_CHIP_STREAM_RANGE_LOW)          driver-side voice / game SFX
//   [MIXER_CHIP_STREAM_RANGE_LOW, 17)         chip emulator streams (alloc'd)
//   [MIXER_FIRST_RESERVED_CHANNEL, 20)        ambient FX (flyback / psnoise / hiss)
//
// Drivers that hardcode sample_start channels for game SFX should stay in the
// low range. Chip emulators (sndhrdwr/) should call
//   mixer_alloc_channel(MIXER_CHIP_STREAM_RANGE_LOW, MIXER_FIRST_RESERVED_CHANNEL)
// when standing up their stream voices. This keeps chip-stream channels out
// of the way of driver-side sample_start so they don't get accidentally torn
// down by a voice-path takeover.
constexpr int MIXER_CHIP_STREAM_RANGE_LOW   = 9;
constexpr int MIXER_FIRST_RESERVED_CHANNEL  = 17;

// Return the lowest channel index in [low, high) that is currently free
// (no XAudio2 voice attached, no sample pinned, not in the software mix
// list). Returns -1 if no channel in the requested range is free.
//
// Typical use:
//   const int ch = mixer_alloc_channel();             // anywhere in [0, 17)
//   const int ch = mixer_alloc_channel(0, 8);         // restrict to low half
//   stream_start(ch, 0, 16, fps);                     // claim the channel
//
// The "free" check inspects actual channel state, so a channel released by
// sample_stop / sample_stop_mixer / stream_stop is immediately available
// again. The caller owns the returned channel until they call the matching
// stop function (or until samples_stop_all / mixer_end fires).
//
// Allocation is single-threaded by contract: call from the same thread that
// drives mixer init / driver startup.
int mixer_alloc_channel(int low = 0, int high = MIXER_FIRST_RESERVED_CHANNEL);

unsigned char Make8bit(int16_t sample);
short Make16bit(uint8_t sample);

// Mixer streaming
void sample_start_mixer(int chanid, int samplenum, int loop);
void sample_stop_mixer(int chanid);
void sample_end_mixer(int chanid);

// Streaming functions
int create_sample(int bits, bool is_stereo, int freq, int len, const std::string& name);
void stream_start(int chanid, int stream, int bits, int frame_rate, bool stereo);
void stream_start(int chanid, int stream, int bits, int frame_rate);
void stream_stop(int chanid, int stream);
void stream_update(int chanid, short* data);
void stream_update(int chanid, unsigned char* data);

// Tell the mixer that this stream's source data is at native_rate Hz, not SYS_FREQ.
// Resizes the channel's sample buffer to native_rate / fps frames (preserving the
// per-update duration), updates the SAMPLE format, and sets the channel's
// resampling step so the mix loop interpolates source -> output rate inline.
// After this call, stream_update should be passed buffers sized for native_rate.
// Safe to call any time after stream_start. Has no effect on non-stream channels.
void stream_set_native_rate(int chanid, int native_rate);

// Stops all samples and clears the mixer list
void samples_stop_all();

// Remove a sample from the registry. If any channel is still playing it, the
// SAMPLE's memory stays alive (pinned by CHANNEL::playing_sample) until that
// channel stops/finishes. Safe to call on a currently-playing sample.
// After remove, the sample ID cannot be reused; load a new file to get a new ID.
void sample_remove(int samplenum);

void pause_audio();
void restore_audio();

// Wav File Loader Header:
int WavLoadFileInternal(unsigned char* buffer, int fileSize, SAMPLE* audioFile);

// Resampling functions
void resample_wav_8(SAMPLE* sample, int new_freq);
void resample_wav_16(SAMPLE* sample, int new_freq, bool use_cubic = true);

#ifdef USE_VUMETER
void mixer_get_vu(float* left, float* right);
void mixer_reset_vu();
#endif

double dBToAmplitude(double db);

// -----------------------------------------------------------------------------
// adjust_volume_dB
// In-place volume adjust on 16-bit PCM by a dB amount. Clamps to int16.
//
// Parameters:
//   samples     - pointer to 16-bit PCM samples (mono or interleaved; unchanged)
//   num_samples - number of 16-bit sample values (not frames)
//   dB          - gain in decibels (positive to boost, negative to cut)
// -----------------------------------------------------------------------------
void adjust_volume_dB(int16_t* samples, size_t num_samples, float dB);

// -----------------------------------------------------------------------------
// linear_interpolation_8    (DEFAULT PATH FOR 8-BIT PCM)
// Endpoint-aligned linear resampler for unsigned 8-bit PCM. No allocation.
//
// Parameters:
//   input        - pointer to 8-bit PCM (unsigned)
//   output       - destination buffer
//   input_size   - number of input samples
//   output_size  - number of output samples to generate
// -----------------------------------------------------------------------------
void linear_interpolation_8(const uint8_t* input,
	uint8_t* output,
	int input_size,
	int output_size);
// -----------------------------------------------------------------------------
// lowpass_postfilter_16
// Optional light 5-tap low-pass postfilter for upsampled 16-bit PCM.
// Helpful to reduce imaging after upsampling. In-place.
//
// Parameters:
//   data    - pointer to 16-bit PCM (mono or interleaved acceptable)
//   samples - number of samples
// -----------------------------------------------------------------------------
void lowpass_postfilter_16(int16_t* data, int32_t samples);

// ============================== OPTIONAL WRAPPERS =============================
// These allocate with new[] and call the *_into() defaults under the hood.
// Use only when you explicitly want the function to allocate for you.
// ============================================================================

// -----------------------------------------------------------------------------
// linear_interpolation_16
// Allocating wrapper. Computes output length from ratio, allocates with new[],
// then calls linear_interpolation_16_into.
// NOTE: These operate on a single PCM stream (mono or deinterleaved). For
// interleaved stereo, resample L and R separately (per-channel).
//
// Parameters:
//   input_data     - pointer to 16-bit PCM samples
//   input_samples  - number of input samples
//   output_data    - [out] receives newly-allocated buffer (new[])
//   output_samples - [out] number of output samples
//   ratio          - output_rate / input_rate (e.g., 2.0 upsamples 22k -> 44k)
// -----------------------------------------------------------------------------
void linear_interpolation_16(const int16_t* input_data,
	int32_t input_samples,
	int16_t** output_data,
	int32_t* output_samples,
	float ratio);

// -----------------------------------------------------------------------------
// cubic_interpolation_16
// Allocating wrapper for higher-quality cubic resampling.
//
// NOTE: These operate on a single PCM stream (mono or deinterleaved). For
// interleaved stereo, resample L and R separately (per-channel).

// Parameters: same semantics as linear_interpolation_16.
// -----------------------------------------------------------------------------
void cubic_interpolation_16(const int16_t* input_data,
	int32_t input_samples,
	int16_t** output_data,
	int32_t* output_samples,
	float ratio);
// -------------------------- Non-allocating 16-bit -----------------------------
// NOTE: These operate on a single PCM stream (mono or deinterleaved). For
// interleaved stereo, resample L and R separately (per-channel).

void linear_interpolation_16_into(const int16_t* input_data,
	int32_t input_samples,
	int16_t* output_data,
	int32_t output_samples);

void cubic_interpolation_16_into(const int16_t* input_data,
	int32_t input_samples,
	int16_t* output_data,
	int32_t output_samples);

//
// WAV Filters
//

void highPassFilter(std::vector<int16_t>& audioSample, float cutoffFreq, float sampleRate);
void lowPassFilter(std::vector<int16_t>& audioSample, float cutoffFreq, float sampleRate);
// -----------------------------------------------------------------------------
// wav_filters.h
// Low-pass filter utilities for post-processing audio buffers.
// -----------------------------------------------------------------------------

// -----------------------------------------------------------------------------
// design_biquad_lowpass
// Compute coefficients for a 2nd-order low-pass biquad filter
// using bilinear transform.
//
// Parameters:
//   fs   - sample rate in Hz
//   fc   - cutoff frequency in Hz
//   Q    - quality factor (default 0.707 for Butterworth)
//
// Outputs (by reference):
//   b0, b1, b2 - numerator coefficients
//   a1, a2     - denominator coefficients (a0 normalized to 1.0)
// -----------------------------------------------------------------------------
void design_biquad_lowpass(float fs, float fc, float Q,
	float& b0, float& b1, float& b2,
	float& a1, float& a2);

// -----------------------------------------------------------------------------
// biquad_lowpass_inplace_i16
// Apply a low-pass biquad filter to an array of int16_t samples in place.
//
// Parameters:
//   x       - pointer to audio buffer
//   n       - number of samples
//   fs      - sample rate in Hz
//   fc      - cutoff frequency in Hz
//   Q       - quality factor (default 0.707 for Butterworth)
//   passes  - how many times to apply the filter (default 1)
//             (more passes = steeper roll-off)
//
// Behavior:
//   - Processes samples in place.
//   - Clamps output to [-32768, 32767].
// -----------------------------------------------------------------------------
void biquad_lowpass_inplace_i16(int16_t* x, int n,
	float fs, float fc,
	float Q = 0.707f,
	int passes = 1);

// WAV SWEEP FUNCTIONS
// -----------------------------------------------------------------------------
// wavsweep_init
// Ensures the sweep worker thread is running. Usually unnecessary to call
// explicitly because all public sweep APIs auto-init the worker.
// -----------------------------------------------------------------------------
void wavsweep_init();

// -----------------------------------------------------------------------------
// wavsweep_shutdown
// Stops the sweep worker thread and clears all active sweeps. Safe to call
// multiple times, and will also be invoked automatically at process exit.
// -----------------------------------------------------------------------------
void wavsweep_shutdown();

// -----------------------------------------------------------------------------
// _mixer_ramp_volume
// Linearly ramp channel volume to endvol over time_ms milliseconds.
// Parameters:
//   voice   - channel index
//   time_ms - duration in milliseconds (<=0 applies immediately)
//   endvol  - target volume in [0..255]
// -----------------------------------------------------------------------------
void mixer_ramp_volume(int voice, int time_ms, int endvol);

// -----------------------------------------------------------------------------
// _mixer_sweep_frequency
// Linearly sweep channel frequency to endfreq over time_ms milliseconds.
// Parameters:
//   voice    - channel index
//   time_ms  - duration in milliseconds (<=0 applies immediately)
//   endfreq  - target frequency in Hz
//
// Note:
//   Works on voice-path and software-mixer channels alike: each step calls
//   sample_set_freq, which sets the voice's frequency ratio or the mixer
//   channel's step_q32.
// -----------------------------------------------------------------------------
void mixer_sweep_frequency(int voice, int time_ms, int endfreq);

// -----------------------------------------------------------------------------
// _mixer_sweep_pan
// Linearly sweep channel pan to endpan over time_ms milliseconds.
// Parameters:
//   voice   - channel index
//   time_ms - duration in milliseconds (<=0 applies immediately)
//   endpan  - target pan in [0..255] (128=center)
// -----------------------------------------------------------------------------
void mixer_sweep_pan(int voice, int time_ms, int endpan);

#endif // MIXER_H
