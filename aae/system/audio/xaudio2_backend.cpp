//==========================================================================
// AAE - Another Arcade Emulator
// Copyright (C) 2026 Tim Cottrill - GNU GPL v3 or later.
//==========================================================================
// =============================================================================
// xaudio2_backend.cpp
// Moved verbatim from mixer.cpp's former xaudio2_init / xaudio2_update /
// xaudio2_stop / GetNextBuffer block. Behavior is unchanged; the file-scope
// globals (pXAudio2, pMasterVoice, pSourceVoice, audioBuffers, bufferSize,
// currentBufferIndex, g_comInitLocal) are now private members.
//
// Master volume default is NOT set here - mixer.cpp owns the volume curve and
// applies the 80% default through its own mixer_set_master_volume after Init
// returns. Init only stands up the streaming infrastructure.
// =============================================================================
#include "wasapi_backend.h"
#include "xaudio2_backend.h"
#include "mixer.h"
#include "mono_stereo_width.h"
#include "output_tone.h"
#include "sys_log.h"
#include "windows_audio_output.h"
#include "async_wav_capture.h"
#include <xapo.h>
#include <mmdeviceapi.h>
#include <propidl.h>
#include <string>
#include <atomic>
#include <cmath>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <mutex>
#include <thread>
#include <vector>

#pragma comment(lib, "ole32.lib")

#define HR(hr) if (FAILED(hr)) { LOG_ERROR("Error at line %d: HRESULT = 0x%08X\n", __LINE__, hr); }

// Converts the platform-neutral WaveFormat to the WAVEFORMATEX that XAudio2's
// CreateSourceVoice requires. Used internally by VoiceCreate; mixer.cpp no
// longer calls this directly (Task 2).
static WAVEFORMATEX ToWaveFormatEx(const WaveFormat& f)
{
	WAVEFORMATEX w{};
	w.wFormatTag      = f.format_tag;
	w.nChannels       = f.channels;
	w.nSamplesPerSec  = f.rate;
	w.nAvgBytesPerSec = f.avg_bytes_sec;
	w.nBlockAlign     = f.block_align;
	w.wBitsPerSample  = f.bits;
	w.cbSize          = f.cb_size;
	return w;
}

// Opaque per-channel voice. mixer.cpp only ever holds a VoiceHandle*; the
// concrete definition (an XAudio2 source voice + its submission buffer)
// lives here. A backend with no per-voice concept (ALSA) would define this
// differently, routing Submit/Start/Stop into its own software mixer.
struct VoiceHandle {
	IXAudio2SourceVoice* voice  = nullptr;
	XAUDIO2_BUFFER       buffer = {};
};

// =============================================================================
// CaptureXAPO: -wavwrite session capture.
//
// A minimal in-place IXAPO installed on the mastering voice - the one point
// where the software-mix source voice AND every per-channel voice are already
// combined, so the recording is exactly what the game outputs (pre-master-
// volume: SetVolume applies after the effect chain, so the file level is
// independent of the user's volume setting).
//
// Process() runs on XAudio2's audio processing thread: it converts the float
// frames to S16, downmixes >2ch endpoints to stereo (ITU-style: C/surrounds
// at -3 dB, LFE dropped), and pushes the chunk into a mutex-guarded queue.
// NO file I/O happens on that thread - a dedicated writer thread drains the
// queue to a WavWriter every ~100 ms and patches the RIFF header each pass.
//
// Implemented against raw IXAPO (no CXAPOBase / xapobase.lib) to keep the
// build dependency-free for both the SDK and the WIN7BUILD redist paths.
// =============================================================================
struct CaptureXAPO final : public IXAPO, public AsyncWavCapture {
	// --- lifetime --------------------------------------------------------
	std::atomic<ULONG> m_refs{ 1 };

	DWORD m_mask = 0;
	win_audio::StereoCaptureFold m_fold;

	// Master-volume scaling. The effect chain runs BEFORE the mastering
	// voice's SetVolume, so without this the capture clips where the
	// speaker output (scaled by the 80%-default master volume) does not.
	// Kept in sync by SetMasterVolume so the file tracks what is heard.
	std::atomic<float> m_gain{ 1.0f };


	// --- IUnknown --------------------------------------------------------
	HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override
	{
		if (!ppv) return E_POINTER;
		if (riid == __uuidof(IUnknown) || riid == __uuidof(IXAPO)) {
			*ppv = static_cast<IXAPO*>(this);
			AddRef();
			return S_OK;
		}
		*ppv = nullptr;
		return E_NOINTERFACE;
	}
	ULONG STDMETHODCALLTYPE AddRef() override
	{
		return m_refs.fetch_add(1, std::memory_order_relaxed) + 1;
	}
	ULONG STDMETHODCALLTYPE Release() override
	{
		const ULONG n = m_refs.fetch_sub(1, std::memory_order_acq_rel) - 1;
		if (n == 0) delete this;
		return n;
	}

	// --- IXAPO -----------------------------------------------------------
	HRESULT STDMETHODCALLTYPE GetRegistrationProperties(
		XAPO_REGISTRATION_PROPERTIES** ppProps) override
	{
		if (!ppProps) return E_POINTER;
		auto* props = static_cast<XAPO_REGISTRATION_PROPERTIES*>(
			CoTaskMemAlloc(sizeof(XAPO_REGISTRATION_PROPERTIES)));
		if (!props) return E_OUTOFMEMORY;
		std::memset(props, 0, sizeof(*props));
		wcscpy_s(props->FriendlyName, L"AAE WAV Capture");
		wcscpy_s(props->CopyrightInfo, L"AAE");
		props->MajorVersion = 1;
		props->MinorVersion = 0;
		props->Flags = XAPO_FLAG_CHANNELS_MUST_MATCH
		             | XAPO_FLAG_FRAMERATE_MUST_MATCH
		             | XAPO_FLAG_BITSPERSAMPLE_MUST_MATCH
		             | XAPO_FLAG_BUFFERCOUNT_MUST_MATCH
		             | XAPO_FLAG_INPLACE_SUPPORTED
		             | XAPO_FLAG_INPLACE_REQUIRED;
		props->MinInputBufferCount = 1;
		props->MaxInputBufferCount = 1;
		props->MinOutputBufferCount = 1;
		props->MaxOutputBufferCount = 1;
		*ppProps = props;
		return S_OK;
	}

	HRESULT STDMETHODCALLTYPE IsInputFormatSupported(
		const WAVEFORMATEX* pOutputFormat,
		const WAVEFORMATEX* pRequestedInputFormat,
		WAVEFORMATEX** ppSupportedInputFormat) override
	{
		(void)pOutputFormat; (void)pRequestedInputFormat;
		if (ppSupportedInputFormat) *ppSupportedInputFormat = nullptr;
		return S_OK; // mastering voice hands us float32 at its own layout
	}

	HRESULT STDMETHODCALLTYPE IsOutputFormatSupported(
		const WAVEFORMATEX* pInputFormat,
		const WAVEFORMATEX* pRequestedOutputFormat,
		WAVEFORMATEX** ppSupportedOutputFormat) override
	{
		(void)pInputFormat; (void)pRequestedOutputFormat;
		if (ppSupportedOutputFormat) *ppSupportedOutputFormat = nullptr;
		return S_OK;
	}

	HRESULT STDMETHODCALLTYPE Initialize(const void*, UINT32) override
	{
		return S_OK;
	}

	void STDMETHODCALLTYPE Reset() override {}

	HRESULT STDMETHODCALLTYPE LockForProcess(
		UINT32 InputLockedParameterCount,
		const XAPO_LOCKFORPROCESS_BUFFER_PARAMETERS* pInputLockedParameters,
		UINT32 OutputLockedParameterCount,
		const XAPO_LOCKFORPROCESS_BUFFER_PARAMETERS* pOutputLockedParameters) override
	{
		(void)OutputLockedParameterCount; (void)pOutputLockedParameters;
		if (InputLockedParameterCount != 1 || !pInputLockedParameters ||
		    !pInputLockedParameters[0].pFormat)
			return E_INVALIDARG;

		m_fold.Configure(m_mask, pInputLockedParameters[0].pFormat->nChannels);
		return S_OK;
	}

	void STDMETHODCALLTYPE UnlockForProcess() override {}

	void STDMETHODCALLTYPE Process(
		UINT32 InputProcessParameterCount,
		const XAPO_PROCESS_BUFFER_PARAMETERS* pInputProcessParameters,
		UINT32 OutputProcessParameterCount,
		XAPO_PROCESS_BUFFER_PARAMETERS* pOutputProcessParameters,
		BOOL IsEnabled) override
	{
		// In-place required: input buffer IS the output buffer; audio always
		// passes through untouched. We only read.
		if (InputProcessParameterCount != 1 || !pInputProcessParameters)
			return;
		const auto& in = pInputProcessParameters[0];
		if (OutputProcessParameterCount == 1 && pOutputProcessParameters) {
			pOutputProcessParameters[0].ValidFrameCount = in.ValidFrameCount;
			pOutputProcessParameters[0].BufferFlags = in.BufferFlags;
		}

		if (!IsEnabled || !active())
			return;
		const UINT32 frames = in.ValidFrameCount;
		if (frames == 0) return;

		std::vector<int16_t> chunk(static_cast<size_t>(frames) * 2);
		if (in.BufferFlags == XAPO_BUFFER_SILENT) {
			// Silence is part of the session - record it as zeros.
			std::memset(chunk.data(), 0, chunk.size() * sizeof(int16_t));
		} else {
			const float* src = static_cast<const float*>(in.pBuffer);
			const float gain = m_gain.load(std::memory_order_relaxed);
			m_fold.Apply(src, chunk.data(), frames, gain);
		}

		enqueue(std::move(chunk));
	}

	UINT32 STDMETHODCALLTYPE CalcInputFrames(UINT32 OutputFrameCount) override
	{
		return OutputFrameCount;
	}
	UINT32 STDMETHODCALLTYPE CalcOutputFrames(UINT32 InputFrameCount) override
	{
		return InputFrameCount;
	}
};

// =============================================================================
// InPlaceFloatXAPO: shared raw-IXAPO boilerplate (same approach as CaptureXAPO,
// no xapobase.lib) for the two in-place float effects below. A derived class
// implements OnLock (format known) and Run (process frames in place).
//
// Process() handles XAPO_BUFFER_SILENT the way both effects need: the buffer
// is zeroed first and then processed, so a delay tail still plays out after
// the input goes silent, and the output is marked VALID. A disabled effect is
// a pure pass-through.
// =============================================================================
struct InPlaceFloatXAPO : public IXAPO {
	std::atomic<ULONG> m_refs{ 1 };
	uint32_t m_channels = 2;
	uint32_t m_rate     = 48000;

	virtual ~InPlaceFloatXAPO() = default;  // Release() deletes through this base
	virtual const wchar_t* Name() const = 0;
	virtual void OnLock() = 0;
	virtual void Run(float* buf, UINT32 frames) = 0;

	HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override
	{
		if (!ppv) return E_POINTER;
		if (riid == __uuidof(IUnknown) || riid == __uuidof(IXAPO)) {
			*ppv = static_cast<IXAPO*>(this);
			AddRef();
			return S_OK;
		}
		*ppv = nullptr;
		return E_NOINTERFACE;
	}
	ULONG STDMETHODCALLTYPE AddRef() override
	{
		return m_refs.fetch_add(1, std::memory_order_relaxed) + 1;
	}
	ULONG STDMETHODCALLTYPE Release() override
	{
		const ULONG n = m_refs.fetch_sub(1, std::memory_order_acq_rel) - 1;
		if (n == 0) delete this;
		return n;
	}

	HRESULT STDMETHODCALLTYPE GetRegistrationProperties(
		XAPO_REGISTRATION_PROPERTIES** ppProps) override
	{
		if (!ppProps) return E_POINTER;
		auto* props = static_cast<XAPO_REGISTRATION_PROPERTIES*>(
			CoTaskMemAlloc(sizeof(XAPO_REGISTRATION_PROPERTIES)));
		if (!props) return E_OUTOFMEMORY;
		std::memset(props, 0, sizeof(*props));
		wcscpy_s(props->FriendlyName, Name());
		wcscpy_s(props->CopyrightInfo, L"AAE");
		props->MajorVersion = 1;
		props->MinorVersion = 0;
		props->Flags = XAPO_FLAG_CHANNELS_MUST_MATCH
		             | XAPO_FLAG_FRAMERATE_MUST_MATCH
		             | XAPO_FLAG_BITSPERSAMPLE_MUST_MATCH
		             | XAPO_FLAG_BUFFERCOUNT_MUST_MATCH
		             | XAPO_FLAG_INPLACE_SUPPORTED
		             | XAPO_FLAG_INPLACE_REQUIRED;
		props->MinInputBufferCount = 1;
		props->MaxInputBufferCount = 1;
		props->MinOutputBufferCount = 1;
		props->MaxOutputBufferCount = 1;
		*ppProps = props;
		return S_OK;
	}

	HRESULT STDMETHODCALLTYPE IsInputFormatSupported(
		const WAVEFORMATEX*, const WAVEFORMATEX*, WAVEFORMATEX** ppSupported) override
	{
		if (ppSupported) *ppSupported = nullptr;
		return S_OK;
	}
	HRESULT STDMETHODCALLTYPE IsOutputFormatSupported(
		const WAVEFORMATEX*, const WAVEFORMATEX*, WAVEFORMATEX** ppSupported) override
	{
		if (ppSupported) *ppSupported = nullptr;
		return S_OK;
	}
	HRESULT STDMETHODCALLTYPE Initialize(const void*, UINT32) override { return S_OK; }
	void STDMETHODCALLTYPE Reset() override {}

	HRESULT STDMETHODCALLTYPE LockForProcess(
		UINT32 InputLockedParameterCount,
		const XAPO_LOCKFORPROCESS_BUFFER_PARAMETERS* pInputLockedParameters,
		UINT32, const XAPO_LOCKFORPROCESS_BUFFER_PARAMETERS*) override
	{
		if (InputLockedParameterCount != 1 || !pInputLockedParameters ||
		    !pInputLockedParameters[0].pFormat)
			return E_INVALIDARG;
		m_channels = pInputLockedParameters[0].pFormat->nChannels;
		m_rate     = pInputLockedParameters[0].pFormat->nSamplesPerSec;
		if (m_channels < 1 || m_channels > 8) return E_INVALIDARG;
		OnLock();
		return S_OK;
	}
	void STDMETHODCALLTYPE UnlockForProcess() override {}

	void STDMETHODCALLTYPE Process(
		UINT32 InputProcessParameterCount,
		const XAPO_PROCESS_BUFFER_PARAMETERS* pIn,
		UINT32 OutputProcessParameterCount,
		XAPO_PROCESS_BUFFER_PARAMETERS* pOut,
		BOOL IsEnabled) override
	{
		if (InputProcessParameterCount != 1 || !pIn) return;
		const UINT32 frames = pIn[0].ValidFrameCount;
		XAPO_BUFFER_FLAGS outFlags = pIn[0].BufferFlags;

		if (IsEnabled && pIn[0].pBuffer && frames > 0) {
			float* buf = static_cast<float*>(pIn[0].pBuffer);
			if (pIn[0].BufferFlags == XAPO_BUFFER_SILENT)
				std::memset(buf, 0, (size_t)frames * m_channels * sizeof(float));
			Run(buf, frames);
			outFlags = XAPO_BUFFER_VALID;
		}
		if (OutputProcessParameterCount == 1 && pOut) {
			pOut[0].ValidFrameCount = frames;
			pOut[0].BufferFlags = outFlags;
		}
	}

	UINT32 STDMETHODCALLTYPE CalcInputFrames(UINT32 n) override  { return n; }
	UINT32 STDMETHODCALLTYPE CalcOutputFrames(UINT32 n) override { return n; }
};

// =============================================================================
// WidenXAPO: SOUNDBAR mode. Sits on a 2-channel submix ("widen bus") that only
// mono per-channel voices send to. mid = 0.5*(L+R) goes through MonoStereoWidth
// (12 ms late, 0.7, +dl to L, -dl to R) - the float twin of what voice_mixer.cpp
// does for mono voices on Linux. Dual mono in, correlated-but-not-identical L/R
// out, so a TV/soundbar that derives rears and sub from L-R has something to
// work with.
// =============================================================================
struct WidenXAPO final : public InPlaceFloatXAPO {
	MonoStereoWidth m_width;

	const wchar_t* Name() const override { return L"AAE Mono Widen"; }
	void OnLock() override { m_width.configure(true, m_rate); }
	void Run(float* buf, UINT32 frames) override
	{
		if (m_channels != 2) return;
		for (UINT32 i = 0; i < frames; ++i) {
			float dl, dr;
			m_width.processf(0.5f * (buf[i * 2] + buf[i * 2 + 1]), dl, dr);
			buf[i * 2]     += dl;
			buf[i * 2 + 1] += dr;
		}
	}
};

// =============================================================================
// ToneXAPO: global "cabinet tone" output filter ([main] audio_filter). First
// effect on the mastering voice, always installed; OFF is a true bypass inside
// OutputTone. The preset is read live every buffer (menu changes are heard at
// once). Sits before the upmix and the capture so -wavwrite records what is heard.
// =============================================================================
struct ToneXAPO final : public InPlaceFloatXAPO {
	OutputTone m_tone;

	const wchar_t* Name() const override { return L"AAE Output Tone"; }
	void OnLock() override { m_tone.configure(m_rate, m_channels); }
	void Run(float* buf, UINT32 frames) override
	{
		m_tone.process(buf, frames, mixer_get_output_filter());
	}
};

// =============================================================================
// Upmix the mastering voice's native speaker layout after the tone filter.
struct UpmixXAPO final : public InPlaceFloatXAPO {
	explicit UpmixXAPO(DWORD mask) : m_mask(mask) {}

	const wchar_t* Name() const override { return L"AAE Surround Upmix"; }
	void OnLock() override { m_upmix.Configure(m_mask, m_channels, m_rate); }
	void Run(float* buf, UINT32 frames) override { m_upmix.Apply(buf, frames); }

private:
	DWORD m_mask;
	win_audio::SurroundUpmix m_upmix;
};

namespace {
win_audio::EndpointInfo QueryDefaultEndpoint()
{
	IMMDeviceEnumerator* enumerator = nullptr;
	if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
	                            __uuidof(IMMDeviceEnumerator), reinterpret_cast<void**>(&enumerator))))
		return {};

	win_audio::EndpointInfo info;
	IMMDevice* device = nullptr;
	if (SUCCEEDED(enumerator->GetDefaultAudioEndpoint(eRender, eConsole, &device))) {
		info = win_audio::QueryEndpoint(device);
		device->Release();
	}
	enumerator->Release();
	return info;
}
} // namespace

bool XAudio2Backend::Init(int rateHz, int fps)
{
	HRESULT hr;

	m_rate = rateHz;
	m_fps = fps;
	m_frames_per_update = rateHz / fps;             // fixed integer frames per update

	const int remainder = rateHz % fps;
	if (remainder != 0) {
		LOG_INFO("XAudio2Backend::Init: %d Hz / %d FPS leaves remainder %d (using %d frames per update)",
			rateHz, fps, remainder, m_frames_per_update);
	}

	HRESULT hrCI = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
	if (hrCI == S_OK || hrCI == S_FALSE) m_com_init_local = true;

	HR(XAudio2Create(&m_xaudio2, 0, XAUDIO2_DEFAULT_PROCESSOR));

	// ---- Output mode (decided once) --------------------------------------
	// audio_output has already been resolved by the emulator into speakers /
	// hdmi_passthrough (aae_emulator.cpp); the raw value is only for the log.
	const auto ep = QueryDefaultEndpoint();
	const int hdmiKey = mixer_get_hdmi_passthrough();
	const int speakers = mixer_get_speaker_config();
	const int audioOut = mixer_get_audio_output();
	static const char* const kOutNames[4] = { "auto", "soundbar", "surround", "stereo" };
	using Mode = win_audio::OutputMode;
	const auto policy = win_audio::ResolveOutput(ep, speakers, hdmiKey, audioOut);
	const auto mode = policy.mode;
	const bool digitalEndpoint = policy.digital, headphones = policy.headphones;

	const UINT32 masterChannels = (mode == Mode::Native) ? XAUDIO2_DEFAULT_CHANNELS : 2;
	HR(m_xaudio2->CreateMasteringVoice(&m_master, masterChannels, rateHz, 0, 0));

	// Capture the actual output layout. With XAUDIO2_DEFAULT_CHANNELS the
	// channel count comes from the OS-configured endpoint (a stereo endpoint
	// reports 2; a 5.1 endpoint reports 6; a stereo endpoint with Windows
	// Sonic for Headphones enabled reports 8 because Sonic exposes itself
	// as 7.1 to applications and renders to stereo downstream).
	{
		XAUDIO2_VOICE_DETAILS details{};
		m_master->GetVoiceDetails(&details);
		m_output_channels = details.InputChannels;
		DWORD mask = 0;
		if (SUCCEEDED(m_master->GetChannelMask(&mask))) {
			m_output_channel_mask = mask;
		}
		// A 2-channel master is FL/FR whatever the endpoint's own mask says.
		if (mode != Mode::Native || m_output_channels == 2)
			m_output_channel_mask = SPEAKER_FRONT_LEFT | SPEAKER_FRONT_RIGHT;
		LOG_INFO("XAudio2Backend::Init: master %u channels, mask=0x%08X",
			m_output_channels, m_output_channel_mask);
	}

	const char* rawName = kOutNames[(audioOut >= 0 && audioOut <= 3) ? audioOut : 0];
	const char* ffName  = win_audio::FormFactorName(ep.formFactor);
	const char* epName  = ep.name.empty() ? "unknown" : ep.name.c_str();

	// Master chain at Init: [tone, upmix?]. Tone is always first and always
	// installed (OFF is a pass-through inside OutputTone). If the chain with
	// tone is refused, fall back to the chain without it.
	m_tone = new ToneXAPO();
	auto installInitChain = [this]() -> HRESULT {
		HRESULT chr = ApplyMasterChain();
		if (FAILED(chr) && m_tone) {
			LOG_ERROR("XAudio2: installing the output tone filter failed (hr=0x%08X) - continuing without it", (unsigned)chr);
			m_tone->Release();
			m_tone = nullptr;
			chr = ApplyMasterChain();
		}
		return chr;
	};
	if (mode != Mode::Native) installInitChain();

	if (mode == Mode::Soundbar) {
		m_hdmiStereo = true;
		m_modeDesc = digitalEndpoint ? "SOUNDBAR (HDMI)" : "SOUNDBAR";

		// 2-channel widen bus: only mono per-channel voices send here (see
		// VoiceCreate). WidenXAPO adds the delayed antiphase copy in place.
		auto* widen = new WidenXAPO();
		XAUDIO2_EFFECT_DESCRIPTOR desc{};
		desc.pEffect = static_cast<IXAPO*>(widen);
		desc.InitialState = TRUE;
		desc.OutputChannels = 2;
		XAUDIO2_EFFECT_CHAIN chain{ 1, &desc };
		hr = m_xaudio2->CreateSubmixVoice(&m_widenBus, 2, rateHz, 0, 1, nullptr, &chain);
		widen->Release();   // the chain holds its own reference
		if (FAILED(hr)) {
			LOG_ERROR("XAudio2: widen bus creation failed (hr=0x%08X) - mono voices will not be widened", (unsigned)hr);
			m_widenBus = nullptr;
		}
		LOG_INFO("XAudio2: audio_output=%s -> SOUNDBAR (%s; endpoint '%s', form factor %s): "
		         "mono sources widened for the TV/soundbar's own upmix, stereo PCM on FL/FR%s",
		         rawName, policy.reason, epName, ffName,
		         m_widenBus ? "" : " (voice widener unavailable)");
	} else if (mode == Mode::Stereo) {
		m_modeDesc = "STEREO";
		LOG_INFO("XAudio2: audio_output=%s -> STEREO (%s; endpoint '%s', form factor %s): "
		         "plain 2-channel output, no processing",
		         rawName, policy.reason, epName, ffName);
	} else {
		// NATIVE: keep the OS layout. On a real >2 channel endpoint (not the
		// 8-channel Windows Sonic for Headphones view of a headphone device)
		// fill center/LFE/surrounds ourselves - the stock matrix leaves them empty.
		if (m_output_channels > 2 && !headphones) {
			std::array<win_audio::Role, 8> roles{};
			if (m_output_channels <= roles.size() &&
			    win_audio::ResolveRoles(m_output_channel_mask, m_output_channels, roles.data())) {
				m_upmix = new UpmixXAPO(m_output_channel_mask);   // keep our ref for chain rebuilds
				if (FAILED(installInitChain())) {
					LOG_ERROR("XAudio2: installing the surround upmix failed - fronts only");
					m_upmix->Release();
					m_upmix = nullptr;
					ApplyMasterChain();
				}
			} else {
				LOG_WARN("XAudio2: %u-channel layout (mask 0x%08X) not supported by the upmix - fronts only",
					m_output_channels, m_output_channel_mask);
			}
			if (!m_upmix) installInitChain();   // tone only
		} else {
			installInitChain();                  // tone only
		}

		if (headphones && m_output_channels > 2)
			m_modeDesc = "STEREO (HEADPHONES)";
		else if (m_upmix)
			m_modeDesc = m_output_channels == 6 ? "5.1 SURROUND (6 CH)"
			           : m_output_channels == 8 ? "7.1 SURROUND (8 CH)"
			           : "SURROUND";
		else if (headphones)
			m_modeDesc = "STEREO (HEADPHONES)";
		else if (m_output_channels == 2)
			m_modeDesc = "NATIVE 2 CH";
		else
			m_modeDesc = "NATIVE";

		if (speakers == 6 && m_output_channels == 2)
			LOG_WARN("XAudio2: speakers=6/audio_output=surround but the output device is stereo - set it to 5.1 in "
			         "Windows Sound settings > device > Speaker setup / Configure");

		LOG_INFO("XAudio2: audio_output=%s -> NATIVE (%s; endpoint '%s', form factor %s): %u channels, mask 0x%08X, "
		         "surround upmix %s",
		         rawName, policy.reason, epName, ffName, m_output_channels, m_output_channel_mask,
		         m_upmix ? "ON (fronts untouched, center/LFE/surrounds added)"
		                 : (headphones && m_output_channels > 2 ? "OFF (headphone endpoint)" : "OFF"));
	}

	// Stereo 16-bit PCM source voice
	WAVEFORMATEX wf = {};
	wf.wFormatTag = WAVE_FORMAT_PCM;
	wf.nChannels = 2;
	wf.nSamplesPerSec = rateHz;
	wf.wBitsPerSample = 16;
	wf.nBlockAlign = wf.nChannels * wf.wBitsPerSample / 8; // 4 bytes per stereo frame
	wf.nAvgBytesPerSec = wf.nSamplesPerSec * wf.nBlockAlign;
	wf.cbSize = 0;

	hr = m_xaudio2->CreateSourceVoice(&m_source, &wf, XAUDIO2_VOICE_NOPITCH,
		XAUDIO2_DEFAULT_FREQ_RATIO, nullptr, nullptr, nullptr);
	if (FAILED(hr)) {
		LOG_ERROR("Failed to create source voice: hr=0x%08X", (unsigned)hr);
		Shutdown();
		return false;
	}

	const int buffer_duration_ms = 1000 / fps;
	LOG_INFO("XAudio2Backend::Init: FramesPerUpdate=%d (~%d ms per update)",
		m_frames_per_update, buffer_duration_ms);

	// Allocate ring buffers: frames * 4 bytes, plus one frame of headroom --
	// when rateHz % fps != 0 the mixer pays back the truncation by mixing
	// N+1 samples on some frames (see mixer_update_internal), and those
	// frames must not overrun the buffer.
	m_buffer_size = (m_frames_per_update + 1) * wf.nBlockAlign;
	for (int i = 0; i < kNumBuffers; ++i) {
		m_buffers[i] = new BYTE[m_buffer_size];
		std::memset(m_buffers[i], 0, m_buffer_size);
	}

	HR(m_source->Start());
	m_current = 0;
	return true;
}

uint8_t* XAudio2Backend::GetNextBuffer()
{
	return m_buffers[m_current];
}

bool XAudio2Backend::Submit(uint8_t* buffer, uint32_t bufferLength)
{
	if (!m_source) {
		LOG_ERROR("XAudio2Backend::Submit: no source voice");
		return false;
	}
	if (bufferLength == 0) return true;

	// Check voice state to prevent overwriting data currently being played
	XAUDIO2_VOICE_STATE state;
	m_source->GetState(&state);

	// Underrun diagnostic: an empty queue at submit time (after the first
	// few frames) means the voice ran dry and played silence -- an audible
	// gap. Rate-limited so a struggling system doesn't flood the log.
	{
		static int s_submits = 0;
		static int s_underruns = 0;
		++s_submits;
		if (state.BuffersQueued == 0 && s_submits > 3) {
			++s_underruns;
			if (s_underruns <= 10 || (s_underruns % 100) == 0) {
				LOG_INFO("XAudio2: output ran dry before submit #%d (underrun #%d)",
					s_submits, s_underruns);
			}
		}
	}

	// If we have too many buffers queued, the game loop is running too fast.
	// We should drop this frame or wait. For a game engine, dropping/skipping
	// update is usually better than stalling the main thread.
	if (state.BuffersQueued >= kNumBuffers - 1) {
		LOG_INFO("Audio warning: Ring buffer full, skipping update to prevent overwrite.");
		return true;
	}

	BYTE* payload = buffer ? buffer : m_buffers[m_current];

	// Safety clamp
	if (!buffer && bufferLength > m_buffer_size) {
		bufferLength = (uint32_t)m_buffer_size;
	}

	XAUDIO2_BUFFER xb = {};
	xb.AudioBytes = bufferLength;
	xb.pAudioData = payload;

	HRESULT hr = m_source->SubmitSourceBuffer(&xb);
	if (FAILED(hr)) {
		LOG_ERROR("XAudio2Backend::Submit: SubmitSourceBuffer failed, hr=0x%08X", (unsigned)hr);
		return false;
	}

	// Only advance index if submission succeeded
	m_current = (m_current + 1) % kNumBuffers;
	return true;
}

// Discards stream buffers that were submitted but not yet played.
void XAudio2Backend::FlushStream()
{
	if (!m_source) return;
	m_source->Stop();
	m_source->FlushSourceBuffers();
	m_source->Start();
}

void XAudio2Backend::Shutdown()
{
	CaptureStop();

	// Order: source voices (the per-channel voices are destroyed by the mixer
	// before this runs), then the widen bus they send to, then the master.
	if (m_source) { m_source->DestroyVoice(); m_source = nullptr; }
	if (m_widenBus) { m_widenBus->DestroyVoice(); m_widenBus = nullptr; }
	if (m_master) { m_master->DestroyVoice(); m_master = nullptr; }
	if (m_upmix)  { m_upmix->Release(); m_upmix = nullptr; }
	if (m_tone)   { m_tone->Release();  m_tone = nullptr; }
	if (m_xaudio2) { m_xaudio2->Release();    m_xaudio2 = nullptr; }

	for (int i = 0; i < kNumBuffers; ++i) {
		delete[] m_buffers[i];
		m_buffers[i] = nullptr;
	}
	m_buffer_size = 0;
	m_current = 0;
	m_rate = 0;
	m_fps = 0;
	m_frames_per_update = 0;
	m_output_channels = 0;
	m_output_channel_mask = 0;
	m_hdmiStereo = false;
	m_modeDesc = "";

	if (m_com_init_local) { CoUninitialize(); m_com_init_local = false; }
}

void XAudio2Backend::SetMasterVolume(float linear)
{
	if (m_master) m_master->SetVolume(linear);
	// Keep any -wavwrite capture at the audible level (see CaptureXAPO::m_gain).
	if (m_capture_xapo) m_capture_xapo->m_gain.store(linear, std::memory_order_relaxed);
}

float XAudio2Backend::GetMasterVolume() const
{
	float v = 1.0f;
	if (m_master) m_master->GetVolume(&v);
	return v;
}

// -----------------------------------------------------------------------------
// -wavwrite session capture (see CaptureXAPO above). Start installs the
// capture effect on the mastering voice; Stop removes it and finalizes the
// WAV. Stop is idempotent and also runs from Shutdown().
// -----------------------------------------------------------------------------
bool XAudio2Backend::CaptureStart(const char* path)
{
	if (!m_master) {
		LOG_ERROR("CaptureStart: no mastering voice");
		return false;
	}
	if (m_capture_xapo) {
		LOG_ERROR("CaptureStart: capture already running");
		return false;
	}

	auto* xapo = new CaptureXAPO();
	xapo->m_mask = m_output_channel_mask;
	xapo->m_gain.store(GetMasterVolume(), std::memory_order_relaxed);
	if (!xapo->StartFile(path, m_rate)) {
		xapo->Release();
		return false;
	}

	// Chain = [tone, upmix if active, capture]: the file records the final
	// (filtered) output, and tone/upmix stay installed across start/stop.
	m_capture_xapo = xapo;  // keep our ref; the chain holds its own
	const HRESULT hr = ApplyMasterChain();
	if (FAILED(hr)) {
		LOG_ERROR("CaptureStart: SetEffectChain failed, hr=0x%08X", (unsigned)hr);
		m_capture_xapo = nullptr;
		ApplyMasterChain();   // restore the chain without capture
		xapo->StopFile();
		xapo->Release();
		return false;
	}

	LOG_INFO("CaptureStart: recording session audio to '%s'", path);
	return true;
}

void XAudio2Backend::CaptureStop()
{
	if (!m_capture_xapo) return;

	// Detach the effect first so Process() stops being called, then stop
	// the writer and finalize the file.
	CaptureXAPO* cap = m_capture_xapo;
	m_capture_xapo = nullptr;   // ApplyMasterChain builds the chain without it
	if (m_master) ApplyMasterChain();
	cap->StopFile();
	cap->Release();
	LOG_INFO("CaptureStop: recording finalized");
}

// One place that builds the mastering-voice effect chain:
// [tone, upmix if m_upmix, capture if m_capture_xapo], each with the master's
// channel count. Tone is first so the capture records what is heard.
HRESULT XAudio2Backend::ApplyMasterChain()
{
	if (!m_master) return E_FAIL;
	XAUDIO2_EFFECT_DESCRIPTOR descs[3]{};
	UINT32 n = 0;
	if (m_tone) {
		descs[n].pEffect = static_cast<IXAPO*>(m_tone);
		descs[n].InitialState = TRUE;
		descs[n].OutputChannels = m_output_channels;
		++n;
	}
	if (m_upmix) {
		descs[n].pEffect = static_cast<IXAPO*>(m_upmix);
		descs[n].InitialState = TRUE;
		descs[n].OutputChannels = m_output_channels;
		++n;
	}
	if (m_capture_xapo) {
		descs[n].pEffect = static_cast<IXAPO*>(m_capture_xapo);
		descs[n].InitialState = TRUE;
		descs[n].OutputChannels = m_output_channels;
		++n;
	}
	if (n == 0) return m_master->SetEffectChain(nullptr);
	XAUDIO2_EFFECT_CHAIN chain{ n, descs };
	return m_master->SetEffectChain(&chain);
}

// -----------------------------------------------------------------------------
// Per-channel voice path (moved from mixer.cpp as part of Task 2). mixer.cpp
// now only holds a VoiceHandle*; every XAudio2 call lives here.
// -----------------------------------------------------------------------------

VoiceHandle* XAudio2Backend::VoiceCreate(const WaveFormat& fmt)
{
	if (!m_xaudio2) return nullptr;

	auto* h = new VoiceHandle();
	const WAVEFORMATEX wfx = ToWaveFormatEx(fmt);

	// The 8.0f max frequency ratio is important here and required for the
	// StarCastle drone (extreme pitch shift).
	// SOUNDBAR: mono voices go through the widen bus (their only send); stereo
	// voices keep the default send to the master.
	XAUDIO2_SEND_DESCRIPTOR send{ 0, m_widenBus };
	XAUDIO2_VOICE_SENDS sends{ 1, &send };
	const bool viaBus = m_widenBus && fmt.channels == 1;
	if (FAILED(m_xaudio2->CreateSourceVoice(&h->voice, &wfx, 0, 8.0f, nullptr,
	                                        viaBus ? &sends : nullptr))) {
		delete h;
		return nullptr;
	}
	return h;
}

void XAudio2Backend::VoiceDestroy(VoiceHandle* v)
{
	if (!v) return;
	if (v->voice) v->voice->DestroyVoice();
	delete v;
}

bool XAudio2Backend::VoiceSubmit(VoiceHandle* v, const uint8_t* data,
                                 uint32_t bytes, bool loop)
{
	if (!v || !v->voice) return false;
	std::memset(&v->buffer, 0, sizeof(v->buffer));
	v->buffer.AudioBytes = bytes;
	v->buffer.pAudioData = data;
	v->buffer.LoopCount  = loop ? XAUDIO2_LOOP_INFINITE : 0;
	if (FAILED(v->voice->SubmitSourceBuffer(&v->buffer))) {
		LOG_ERROR("VoiceSubmit: SubmitSourceBuffer failed");
		return false;
	}
	return true;
}

bool XAudio2Backend::VoiceStart(VoiceHandle* v)
{
	if (!v || !v->voice) return false;
	if (FAILED(v->voice->Start())) {
		LOG_ERROR("VoiceStart: Start failed");
		return false;
	}
	return true;
}

void XAudio2Backend::VoiceStop(VoiceHandle* v)
{
	if (!v || !v->voice) return;
	v->voice->Stop();
}

void XAudio2Backend::VoiceFlush(VoiceHandle* v)
{
	if (!v || !v->voice) return;
	v->voice->FlushSourceBuffers();
}

void XAudio2Backend::VoiceExitLoop(VoiceHandle* v)
{
	if (!v || !v->voice) return;
	// Affects only buffers submitted with XAUDIO2_LOOP_INFINITE; the current
	// pass still plays to completion.
	v->voice->ExitLoop();
}

void XAudio2Backend::VoiceSetVolume(VoiceHandle* v, float gain)
{
	if (!v || !v->voice) return;
	v->voice->SetVolume(gain);
}

void XAudio2Backend::VoiceSetFrequencyRatio(VoiceHandle* v, float ratio)
{
	if (!v || !v->voice) return;
	v->voice->SetFrequencyRatio(ratio);
}

uint32_t XAudio2Backend::VoiceBuffersQueued(VoiceHandle* v)
{
	if (!v || !v->voice) return 0;
	XAUDIO2_VOICE_STATE st{};
	v->voice->GetState(&st, XAUDIO2_VOICE_NOSAMPLESPLAYED);
	return st.BuffersQueued;
}

uint32_t XAudio2Backend::VoiceInputChannels(VoiceHandle* v)
{
	if (!v || !v->voice) return 0;
	XAUDIO2_VOICE_DETAILS details{};
	v->voice->GetVoiceDetails(&details);
	return details.InputChannels;
}

bool XAudio2Backend::VoiceSetOutputMatrix(VoiceHandle* v, uint32_t srcChannels,
                                          uint32_t dstChannels, const float* matrix)
{
	if (!v || !v->voice) return false;
	HRESULT hr = v->voice->SetOutputMatrix(nullptr, srcChannels, dstChannels, matrix);
	if (FAILED(hr)) {
		LOG_ERROR("VoiceSetOutputMatrix: SetOutputMatrix failed, hr=0x%08X", (unsigned)hr);
		return false;
	}
	return true;
}

// -----------------------------------------------------------------------------
// The Windows implementation of the platform factory.
// -----------------------------------------------------------------------------

static bool use_wasapi = false;

void audio_backend_select(const char* name)
{
	use_wasapi = name && _stricmp(name, "wasapi") == 0;
	if (name && *name && !use_wasapi && _stricmp(name, "xaudio2") != 0)
		LOG_WARN("Unknown audio_backend '%s'; using xaudio2", name);
}

std::unique_ptr<IAudioBackend> create_audio_backend()
{
	if (use_wasapi)
		return std::make_unique<WasapiBackend>();
	return std::make_unique<XAudio2Backend>();
}
