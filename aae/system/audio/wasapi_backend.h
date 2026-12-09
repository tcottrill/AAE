// AAE - Another Arcade Emulator. GNU GPL v3 or later.
#pragma once
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "software_voice_backend.h"
#include "async_wav_capture.h"
#include "output_tone.h"
#include "windows_audio_output.h"
#include <windows.h>
#include <future>
#include <mutex>
#include <thread>
#include <vector>

struct IMMDeviceEnumerator;

// Shared-mode output on the Windows default playback endpoint.
class WasapiBackend final : public SoftwareVoiceBackend {
public:
	~WasapiBackend() override { Shutdown(); }
	bool Init(int rate, int fps) override;
	void Shutdown() override;
	uint8_t* GetNextBuffer() override { return reinterpret_cast<uint8_t*>(input.data()); }
	bool Submit(uint8_t* data, uint32_t bytes) override;
	void FlushStream() override;
	void SetMasterVolume(float gain) override { m_mixer.SetMasterVolume(gain); }
	float GetMasterVolume() const override { return m_mixer.GetMasterVolume(); }
	uint32_t OutputChannelCount() const override { return outputChannels; }
	uint32_t OutputChannelMask() const override { return outputMask; }
	bool HdmiStereoActive() const override { return widen; }
	const char* OutputModeDescription() const override { return modeDescription; }
	bool CaptureStart(const char* path) override { CaptureStop(); return capture.StartFile(path, m_rate); }
	void CaptureStop() override { capture.StopFile(); }
	bool VoiceSetOutputMatrix(VoiceHandle* v, uint32_t src, uint32_t dst, const float* matrix) override
	{
		if (!v || dst != outputChannels) return false;
		const auto lock = m_mixer.LockVoices();
		if (dst == 2)
			return VoiceMixer::SetStereoMatrix(*soft_of(v), src, dst, matrix, nullptr, 0);
		return VoiceMixer::SetOutputMatrix(*soft_of(v), src, dst, matrix);
	}

private:
	void RenderThread(std::promise<HRESULT> ready);
	HRESULT RunEndpoint(IMMDeviceEnumerator& devices, std::promise<HRESULT>* ready);
	void Mix(int16_t* out, UINT32 frames, bool stereoFallback);
	HANDLE stopEvent = nullptr;
	HANDLE audioEvent = nullptr;
	std::thread worker;
	std::vector<int16_t> input, ring;
	std::vector<float> floatMix;
	std::mutex ringLock;
	size_t head = 0, count = 0;
	bool connected = false;
	bool priming = true, widen = false;
	uint32_t outputChannels = 2;
	uint32_t outputMask = 3;
	const char* modeDescription = "WASAPI STEREO";
	bool upmixEnabled = false;
	OutputTone tone;
	win_audio::SurroundUpmix upmix;
	win_audio::StereoCaptureFold fold;
	AsyncWavCapture capture;
};
