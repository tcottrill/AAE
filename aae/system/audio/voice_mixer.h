//==========================================================================
// AAE - Another Arcade Emulator
// Copyright (C) 2026 Tim Cottrill - GNU GPL v3 or later.
//==========================================================================
//==============================================================================
// voice_mixer.h -- software mixing of IAudioBackend voices into one PCM stream.
//
// XAudio2 provides a hardware-ish voice mixer; ALSA does not - it hands back a
// single PCM stream. So everything IAudioBackend's Voice* methods promise
// (per-voice gain, frequency ratio, looping, queued-buffer counts) has to be
// done in software on such a backend.
//
// This file deliberately contains NO ALSA calls, and no OS calls of any kind.
// The Teensy 4.1 target needs exactly this mixing over a pair of DACs, and a
// second copy of it there would drift from this one. alsa_backend.cpp owns the
// device; this owns the arithmetic.
//==============================================================================
#pragma once

#include <cstdint>
#include <cstddef>
#include <memory>
#include <mutex>
#include <vector>
#include "mono_stereo_width.h"

// One software voice. The backend hands mixer.cpp an opaque VoiceHandle*
// that is really a pointer to one of these.
struct SoftVoice {
	// Largest source channel count the stereo output matrix covers. Voices
	// with more channels than this keep the default channel-for-channel map.
	static constexpr uint32_t kMaxMatrixSrc = 8;
	static constexpr uint32_t kMaxMatrixDst = 8;

	std::vector<uint8_t> data;          // Backend-owned copy of the submitted PCM
	uint32_t channels      = 1;
	uint32_t sampleRate    = 44100;
	uint32_t bitsPerSample = 16;

	double   position      = 0.0;       // Fractional read cursor, in frames
	float    gain          = 1.0f;
	float    freqRatio     = 1.0f;
	bool     looping       = false;
	bool     playing       = false;
	bool     exitLoopReq   = false;     // VoiceExitLoop: finish this pass, then stop
	uint32_t buffersQueued = 0;

	// Destination-major gains. Linux folds its device rows to stereo. WASAPI
	// keeps the native speaker rows for positional sample voices.
	bool     hasMatrix     = false;
	float    outGain[kMaxMatrixDst][kMaxMatrixSrc] = {};
};

class VoiceMixer {
public:
	// outChannels/outRate describe the single stream voices are summed into.
	// widenMono adds the HDMI mono widening to mono voices (mono_stereo_width.h);
	// stereo output only.
	void Configure(uint32_t outChannels, uint32_t outRate, bool widenMono = false);

	// Sums every playing voice into `out` (interleaved int16), REPLACING its
	// contents. frames = samples per channel.
	void MixInto(int16_t* out, uint32_t frames);

	// Writes normalized, unclipped interleaved voice samples before master gain.
	// Returns the master gain captured under the same lock as the voice mix.
	float MixIntoFloat(float* out, uint32_t frames);

	void  SetMasterVolume(float linear);
	float GetMasterVolume() const;

	// Voices are owned here; the backend hands out opaque pointers to them.
	SoftVoice* Create();
	void       Destroy(SoftVoice* v);

	// Fills v's stereo output matrix from an IAudioBackend::VoiceSetOutputMatrix
	// call: srcChannels x dstChannels, DESTINATION-MAJOR (gain from source S to
	// device channel D at matrix[srcChannels * D + S], see audio_backend.h).
	// dstSpeakerBits names each device channel (SPEAKER_xxx values, device
	// interleave order, dstBitCount entries); null means "0 = FL, 1 = FR".
	// Device rows fold onto the stereo voice bus by speaker role: front L/R
	// as they are, center and center-rear/height at 0.7071 to both sides,
	// left/right surrounds at 0.7071 to their side, LFE dropped (the fold
	// CaptureXAPO uses). Returns false, leaving v unchanged, when srcChannels
	// does not match the voice or the matrix is unusable.
	//
	// Caller must hold LockVoices().
	static bool SetStereoMatrix(SoftVoice& v, uint32_t srcChannels, uint32_t dstChannels,
	                            const float* matrix,
	                            const uint32_t* dstSpeakerBits, uint32_t dstBitCount);

	// Store native speaker gains without folding. Caller holds LockVoices().
	static bool SetOutputMatrix(SoftVoice& v, uint32_t srcChannels, uint32_t dstChannels,
	                            const float* matrix);

	// MUST be held by anything outside this class that touches a SoftVoice.
	//
	// The fields of a SoftVoice are written from the GAME thread - VoiceSubmit,
	// VoiceStart, VoiceSetVolume and the rest - while MixInto reads them on the
	// AUDIO thread. Create/Destroy/MixInto took m_lock from the start, but the
	// field writes did not, and VoiceSubmit's data.assign() REALLOCATES the
	// vector that MixInto is holding a raw pointer into. That is a
	// use-after-free, not a benign torn read.
	//
	// Handed out as a scoped lock rather than wrapping every field in its own
	// accessor: the backend's Voice* methods map one-to-one onto IAudioBackend
	// and stay readable as one-liners, and there is a single lock to reason
	// about either way.
	//
	// NOT recursive: do not hold this across a call to Create() or Destroy(),
	// which take it themselves.
	[[nodiscard]] std::unique_lock<std::mutex> LockVoices() const
	{
		return std::unique_lock<std::mutex>(m_lock);
	}

private:
	void Accumulate(uint32_t frames);   // Caller holds m_lock.
	MonoStereoWidth m_width;
	std::vector<int32_t> m_mono;
	mutable std::mutex m_lock;
	std::vector<std::unique_ptr<SoftVoice>> m_voices;
	std::vector<int32_t> m_acc;          // Reused accumulator, see Accumulate
	uint32_t m_outChannels = 2;
	uint32_t m_outRate     = 44100;
	// Placeholder only: mixer_init sets the real master (80% on the squared
	// taper = 0.64 linear, about -3.9 dB) right after the backend starts.
	float    m_master      = 0.64f;
};
