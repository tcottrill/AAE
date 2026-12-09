#pragma once
#include "audio_backend.h"
#include "mixer.h"
#include "voice_mixer.h"
#include <algorithm>

// Both PCM backends use the same sample playback and locking rules.
class SoftwareVoiceBackend : public IAudioBackend {
public:
	VoiceHandle* VoiceCreate(const WaveFormat& fmt) override;
	void         VoiceDestroy(VoiceHandle* v) override;

	bool VoiceSubmit(VoiceHandle* v, const uint8_t* data,
	                 uint32_t bytes, bool loop) override;
	bool VoiceStart(VoiceHandle* v) override;
	void VoiceStop(VoiceHandle* v) override;
	void VoiceFlush(VoiceHandle* v) override;
	void VoiceExitLoop(VoiceHandle* v) override;

	void VoiceSetVolume(VoiceHandle* v, float gain) override;
	void VoiceSetFrequencyRatio(VoiceHandle* v, float ratio) override;

	uint32_t VoiceBuffersQueued(VoiceHandle* v) override;
	uint32_t VoiceInputChannels(VoiceHandle* v) override;
protected:
	VoiceMixer m_mixer;
	// Only the owning backend unwraps the opaque pointer, back to its original type.
	static SoftVoice* soft_of(VoiceHandle* v) { return reinterpret_cast<SoftVoice*>(v); }
};

inline VoiceHandle* SoftwareVoiceBackend::VoiceCreate(const WaveFormat& fmt)
{
	if (fmt.format_tag != AAE_WAVE_FORMAT_PCM ||
	    (fmt.bits != 0 && fmt.bits != 8 && fmt.bits != 16)) return nullptr;
	SoftVoice* s = m_mixer.Create();
	if (!s) return nullptr;

	// Locked separately from Create(), which takes the same non-recursive lock
	// and has already released it. The voice is in the mix list by now, so
	// these writes race the audio thread without this.
	{
		const auto guard = m_mixer.LockVoices();
		s->channels      = fmt.channels ? fmt.channels : 1;
		s->sampleRate    = fmt.rate ? fmt.rate : 44100;
		s->bitsPerSample = fmt.bits ? fmt.bits : 16;
	}

	return reinterpret_cast<VoiceHandle*>(s);
}

inline void SoftwareVoiceBackend::VoiceDestroy(VoiceHandle* v)
{
	if (!v) return;
	m_mixer.Destroy(soft_of(v));
}

inline bool SoftwareVoiceBackend::VoiceSubmit(VoiceHandle* v, const uint8_t* data,
                                    uint32_t bytes, bool loop)
{
	SoftVoice* s = soft_of(v);
	if (!s || !data || bytes == 0) return false;

	// Keep sample allocation and deallocation outside the render thread's lock.
	std::vector<uint8_t> fresh(data, data + bytes);
	{
		const auto guard = m_mixer.LockVoices();
		s->data.swap(fresh);
		s->looping     = loop;
		s->exitLoopReq = false;
		s->position    = 0.0;
		++s->buffersQueued;
	}
	return true;   // `fresh` now holds the old buffer and is freed here
}

inline bool SoftwareVoiceBackend::VoiceStart(VoiceHandle* v)
{
	SoftVoice* s = soft_of(v);
	if (!s) return false;
	const auto guard = m_mixer.LockVoices();
	s->playing = true;
	return true;
}

inline void SoftwareVoiceBackend::VoiceStop(VoiceHandle* v)
{
	if (SoftVoice* s = soft_of(v)) {
		const auto guard = m_mixer.LockVoices();
		s->playing = false;
	}
}

inline void SoftwareVoiceBackend::VoiceFlush(VoiceHandle* v)
{
	if (SoftVoice* s = soft_of(v)) {
		const auto guard = m_mixer.LockVoices();
		s->playing       = false;
		s->position      = 0.0;
		s->buffersQueued = 0;
		s->data.clear();
	}
}

inline void SoftwareVoiceBackend::VoiceExitLoop(VoiceHandle* v)
{
	// Stop looping at the END of the current pass; the tail still plays. The
	// mixer honours this by not rewinding once the cursor runs off the end.
	if (SoftVoice* s = soft_of(v)) {
		const auto guard = m_mixer.LockVoices();
		s->exitLoopReq = true;
	}
}

inline void SoftwareVoiceBackend::VoiceSetVolume(VoiceHandle* v, float gain)
{
	if (SoftVoice* s = soft_of(v)) {
		const auto guard = m_mixer.LockVoices();
		s->gain = std::clamp(gain, 0.0f, 4.0f);
	}
}

inline void SoftwareVoiceBackend::VoiceSetFrequencyRatio(VoiceHandle* v, float ratio)
{
	// Clamped to what the Windows backend actually allows, so a driver that
	// pushes an extreme pitch bend sounds the same on both: XAudio2's minimum
	// ratio (0.0005) and the 8.0 maximum XAudio2Backend::VoiceCreate gives
	// every voice (XAudio2 clamps to that, not to its 1024 API limit).
	if (SoftVoice* s = soft_of(v)) {
		const auto guard = m_mixer.LockVoices();
		s->freqRatio = std::clamp(ratio, 0.0005f, 8.0f);
	}
}

inline uint32_t SoftwareVoiceBackend::VoiceBuffersQueued(VoiceHandle* v)
{
	SoftVoice* s = soft_of(v);
	if (!s) return 0;
	// Read under the lock too: MixInto decrements this when a one-shot drains,
	// and mixer.cpp polls it every frame to decide whether a channel is free.
	const auto guard = m_mixer.LockVoices();
	return s->buffersQueued;
}

inline uint32_t SoftwareVoiceBackend::VoiceInputChannels(VoiceHandle* v)
{
	SoftVoice* s = soft_of(v);
	if (!s) return 0;
	const auto guard = m_mixer.LockVoices();
	return s->channels;
}
