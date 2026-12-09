// AAE - Another Arcade Emulator. GNU GPL v3 or later.
#include "wasapi_backend.h"
#include "sys_log.h"
#include <audioclient.h>
#include <avrt.h>
#include <ks.h>
#include <ksmedia.h>
#include <mmdeviceapi.h>
#include <wrl/client.h>
#include <cwchar>

#pragma comment(lib, "avrt.lib")

using Microsoft::WRL::ComPtr;

namespace {
constexpr DWORD kStereoMask = SPEAKER_FRONT_LEFT | SPEAKER_FRONT_RIGHT;

DWORD NativeMask(const WAVEFORMATEX& format)
{
	if (format.nChannels == 1) return SPEAKER_FRONT_CENTER;
	if (format.nChannels == 2) return kStereoMask;
	if (format.nChannels > OutputTone::kMaxChannels) return 0;

	DWORD mask = 0;
	if (format.wFormatTag == WAVE_FORMAT_EXTENSIBLE &&
	    format.cbSize >= sizeof(WAVEFORMATEXTENSIBLE) - sizeof(WAVEFORMATEX)) {
		mask = reinterpret_cast<const WAVEFORMATEXTENSIBLE&>(format).dwChannelMask;
	}
	if (!mask) {
		switch (format.nChannels) {
		case 4: return KSAUDIO_SPEAKER_QUAD;
		case 6: return KSAUDIO_SPEAKER_5POINT1;
		case 8: return KSAUDIO_SPEAKER_7POINT1_SURROUND;
		default: return 0;
		}
	}
	if ((mask & kStereoMask) != kStereoMask) return 0;
	unsigned channels = 0;
	for (DWORD bits = mask; bits; bits &= bits - 1) ++channels;
	return channels == format.nChannels ? mask : 0;
}

WAVEFORMATEXTENSIBLE PcmFormat(int rate, uint32_t channels, DWORD mask)
{
	WAVEFORMATEXTENSIBLE pcm{};
	const WORD blockAlign = WORD(channels * sizeof(int16_t));
	pcm.Format = { WAVE_FORMAT_EXTENSIBLE, WORD(channels), DWORD(rate),
	               DWORD(rate) * blockAlign, blockAlign, 16,
	               sizeof(WAVEFORMATEXTENSIBLE) - sizeof(WAVEFORMATEX) };
	pcm.Samples.wValidBitsPerSample = 16;
	pcm.dwChannelMask = mask;
	pcm.SubFormat = GUID{ STATIC_KSDATAFORMAT_SUBTYPE_PCM };
	return pcm;
}
} // namespace

bool WasapiBackend::Init(int rate, int fps)
{
	if (fps <= 0 || rate < fps || worker.joinable()) return false;
	m_rate = rate;
	m_fps = fps;
	m_frames_per_update = rate / fps;
	input.resize((size_t(m_frames_per_update) + 1) * 2);
	ring.resize(input.size() * 6);
	stopEvent = CreateEvent(nullptr, TRUE, FALSE, nullptr);
	audioEvent = CreateEvent(nullptr, FALSE, FALSE, nullptr);
	if (!stopEvent || !audioEvent) {
		LOG_ERROR("WASAPI: CreateEvent failed (%lu)", GetLastError());
		Shutdown();
		return false;
	}
	std::promise<HRESULT> ready;
	auto started = ready.get_future();
	worker = std::thread(&WasapiBackend::RenderThread, this, std::move(ready));
	const HRESULT hr = started.get();
	if (FAILED(hr)) {
		LOG_ERROR("WASAPI: opening the default playback device failed (0x%08X)", unsigned(hr));
		Shutdown();
		return false;
	}
	return true;
}

void WasapiBackend::Shutdown()
{
	if (worker.joinable()) {
		SetEvent(stopEvent);
		worker.join();
	}
	CaptureStop();
	if (audioEvent) CloseHandle(audioEvent);
	if (stopEvent) CloseHandle(stopEvent);
	audioEvent = stopEvent = nullptr;
	FlushStream();
}

void WasapiBackend::FlushStream()
{
	std::lock_guard<std::mutex> lock(ringLock);
	head = count = 0;
	priming = true;
}

bool WasapiBackend::Submit(uint8_t* data, uint32_t bytes)
{
	if (!bytes) return true;
	const size_t samples = bytes / sizeof(int16_t);
	if (!data || bytes % 4 || samples > input.size()) return false;
	std::lock_guard<std::mutex> lock(ringLock);
	if (!connected || samples > ring.size() - count) return true;
	const size_t tail = (head + count) % ring.size();
	const size_t first = (std::min)(samples, ring.size() - tail);
	const auto* pcm = reinterpret_cast<const int16_t*>(data);
	std::copy_n(pcm, first, ring.data() + tail);
	std::copy_n(pcm + first, samples - first, ring.data());
	count += samples;
	return true;
}

void WasapiBackend::Mix(int16_t* out, UINT32 frames, bool stereoFallback)
{
	float* mix = floatMix.data();
	const float gain = m_mixer.MixIntoFloat(mix, frames);
	constexpr float pcmScale = 1.0f / 32768.0f;
	{
		std::lock_guard<std::mutex> lock(ringLock);
		if (count >= size_t(m_frames_per_update) * 4) priming = false;
		if (!priming) {
			const size_t wanted = size_t(frames) * 2;
			const size_t available = (std::min)(count, wanted);
			for (size_t i = 0; i < available / 2; ++i) {
				const int left = ring[head];
				const int right = ring[head + 1];
				head += 2;
				if (head == ring.size()) head = 0;
				auto* frame = mix + i * outputChannels;
				if (outputChannels == 1) {
					frame[0] += (left + right) * (pcmScale * 0.5f);
				} else {
					// Valid multichannel masks start with FL and FR in WASAPI order.
					frame[0] += left * pcmScale;
					frame[1] += right * pcmScale;
				}
			}
			count -= available;
			priming = available < wanted;
		}
	}
	tone.process(mix, frames, mixer_get_output_filter());
	if (upmixEnabled) upmix.Apply(mix, frames);
	if (stereoFallback) {
		fold.Apply(mix, out, frames, gain);
	} else {
		const size_t samples = size_t(frames) * outputChannels;
		for (size_t i = 0; i < samples; ++i) {
			const float sample = std::clamp(mix[i] * gain * 32768.0f, -32768.0f, 32767.0f);
			out[i] = static_cast<int16_t>(std::lrintf(sample));
		}
	}
	if (capture.active()) {
		const size_t stereoSamples = size_t(frames) * 2;
		if (outputChannels == 2 || stereoFallback) {
			capture.enqueue(std::vector<int16_t>(out, out + stereoSamples));
		} else {
			std::vector<int16_t> stereo(stereoSamples);
			fold.Apply(mix, stereo.data(), frames, gain);
			capture.enqueue(std::move(stereo));
		}
	}
}

void WasapiBackend::RenderThread(std::promise<HRESULT> ready)
{
	HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
	if (FAILED(hr)) { ready.set_value(hr); return; }
	struct Apartment { ~Apartment() { CoUninitialize(); } } apartment;

	// Without this the render thread runs at normal priority and loses the CPU
	// to the emulator's own threads, which is heard as dropouts.
	struct Mmcss {
		HANDLE task = nullptr;
		~Mmcss() { if (task) AvRevertMmThreadCharacteristics(task); }
	} mmcss;
	DWORD taskIndex = 0;
	mmcss.task = AvSetMmThreadCharacteristicsW(L"Pro Audio", &taskIndex);
	if (!mmcss.task)
		LOG_WARN("WASAPI: Pro Audio thread scheduling unavailable (%lu)", GetLastError());

	ComPtr<IMMDeviceEnumerator> devices;
	hr = CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&devices));
	if (FAILED(hr)) { ready.set_value(hr); return; }

	hr = RunEndpoint(*devices.Get(), &ready);
	if (FAILED(hr)) return;
	bool reopenFailed = false;
	while (WaitForSingleObject(stopEvent, 0) == WAIT_TIMEOUT) {
		if (hr != S_OK && WaitForSingleObject(stopEvent, 1000) != WAIT_TIMEOUT) break;
		hr = RunEndpoint(*devices.Get(), nullptr);
		// Log an outage once, not once per retry.
		if (FAILED(hr) && !reopenFailed)
			LOG_ERROR("WASAPI: reopening the default playback device failed (0x%08X), retrying every second",
			          unsigned(hr));
		reopenFailed = FAILED(hr);
	}
}

HRESULT WasapiBackend::RunEndpoint(IMMDeviceEnumerator& devices, std::promise<HRESULT>* ready)
{
	struct DeviceId {
		LPWSTR value = nullptr;
		~DeviceId() { CoTaskMemFree(value); }
	};
	constexpr DWORD routeCheckMs = 1000;
	DeviceId endpointId;
	ComPtr<IMMDevice> endpoint;
	ComPtr<IAudioClient> client;
	ComPtr<IAudioRenderClient> render;
	HRESULT hr = devices.GetDefaultAudioEndpoint(eRender, eConsole, &endpoint);
	if (SUCCEEDED(hr)) hr = endpoint->GetId(&endpointId.value);
	const auto activate = [&]() {
		return endpoint->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr,
		                          reinterpret_cast<void**>(client.ReleaseAndGetAddressOf()));
	};
	if (SUCCEEDED(hr)) hr = activate();

	uint32_t channels = ready ? 2 : outputChannels;
	DWORD mask = ready ? kStereoMask : outputMask;
	win_audio::EndpointInfo info{};
	win_audio::OutputPolicy policy{};
	if (ready && SUCCEEDED(hr)) {
		info = win_audio::QueryEndpoint(endpoint.Get());
		policy = win_audio::ResolveOutput(info, mixer_get_speaker_config(),
		                                 mixer_get_hdmi_passthrough(), mixer_get_audio_output());
		if (policy.mode == win_audio::OutputMode::Native) {
			WAVEFORMATEX* rawFormat = nullptr;
			const HRESULT mixHr = client->GetMixFormat(&rawFormat);
			std::unique_ptr<WAVEFORMATEX, decltype(&CoTaskMemFree)> format(rawFormat, CoTaskMemFree);
			const DWORD nativeMask = SUCCEEDED(mixHr) && format ? NativeMask(*format) : 0;
			if (nativeMask) {
				channels = format->nChannels;
				mask = nativeMask;
			} else {
				LOG_WARN("WASAPI: default endpoint has no usable native speaker layout, using stereo");
			}
		}
	}

	const DWORD flags = AUDCLNT_STREAMFLAGS_EVENTCALLBACK | AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM
	                  | AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY;
	const auto initialize = [&]() {
		auto pcm = PcmFormat(m_rate, channels, mask);
		if (channels == 2) {
			pcm.Format.wFormatTag = WAVE_FORMAT_PCM;
			pcm.Format.cbSize = 0;
		}
		return client->Initialize(AUDCLNT_SHAREMODE_SHARED, flags, 0, 0, &pcm.Format, nullptr);
	};
	if (SUCCEEDED(hr)) {
		hr = initialize();
		if (FAILED(hr) && channels != 2) {
			const HRESULT nativeError = hr;
			const uint32_t requestedChannels = channels;
			channels = 2;
			mask = kStereoMask;
			hr = activate();
			if (SUCCEEDED(hr)) hr = initialize();
			if (ready || SUCCEEDED(hr)) {
				LOG_WARN("WASAPI: endpoint refused %u-channel PCM (0x%08X), stereo open returned 0x%08X",
				         requestedChannels, unsigned(nativeError), unsigned(hr));
			}
		}
	}
	if (SUCCEEDED(hr)) {
		ResetEvent(audioEvent);
		hr = client->SetEventHandle(audioEvent);
	}
	if (SUCCEEDED(hr)) hr = client->GetService(IID_PPV_ARGS(&render));
	UINT32 capacity = 0;
	if (SUCCEEDED(hr)) hr = client->GetBufferSize(&capacity);
	BYTE* data = nullptr;
	if (SUCCEEDED(hr)) hr = render->GetBuffer(capacity, &data);
	if (SUCCEEDED(hr)) hr = render->ReleaseBuffer(capacity, AUDCLNT_BUFFERFLAGS_SILENT);
	if (SUCCEEDED(hr)) hr = client->Start();
	if (SUCCEEDED(hr) && ready) {
		// Keep this geometry for the life of the mixer. Existing X3DAudio matrices
		// and the listener use it even if Windows moves playback to another device.
		outputChannels = channels;
		outputMask = mask;
		widen = policy.mode == win_audio::OutputMode::Soundbar;
		m_mixer.Configure(outputChannels, m_rate, widen);
		tone.configure(m_rate, outputChannels);
		upmixEnabled = outputChannels > 2 && !policy.headphones &&
		               upmix.Configure(outputMask, outputChannels, m_rate);
		fold.Configure(outputMask, outputChannels);
		if (widen)
			modeDescription = policy.digital ? "WASAPI SOUNDBAR (HDMI)" : "WASAPI SOUNDBAR";
		else if (policy.headphones)
			modeDescription = "WASAPI STEREO (HEADPHONES)";
		else if (outputChannels == 1)
			modeDescription = "WASAPI MONO";
		else if (upmixEnabled && outputChannels == 6)
			modeDescription = "WASAPI 5.1 SURROUND (6 CH)";
		else if (upmixEnabled && outputChannels == 8)
			modeDescription = "WASAPI 7.1 SURROUND (8 CH)";
		else
			modeDescription = outputChannels > 2 ? "WASAPI SURROUND" : "WASAPI STEREO";
		LOG_INFO("Audio output: %s (%s; endpoint '%s', form factor %s), %u channels, mask 0x%08X at %d Hz",
		         modeDescription, policy.reason, info.name.empty() ? "unknown" : info.name.c_str(),
		         win_audio::FormFactorName(info.formFactor), outputChannels, unsigned(outputMask), m_rate);
	}
	const bool stereoFallback = channels == 2 && outputChannels != 2;
	if (SUCCEEDED(hr) && !ready) {
		const auto moved = win_audio::QueryEndpoint(endpoint.Get());
		LOG_INFO("WASAPI: playback reopened on '%s' with %u channels%s",
		         moved.name.empty() ? "unknown" : moved.name.c_str(), channels,
		         stereoFallback ? ", folded from the startup layout" : "");
	}
	if (SUCCEEDED(hr)) {
		floatMix.resize(size_t(capacity) * outputChannels);
		std::lock_guard<std::mutex> lock(ringLock);
		connected = true;
	}
	if (ready) ready->set_value(hr);
	if (FAILED(hr)) return hr;

	HANDLE events[] = { stopEvent, audioEvent };
	ULONGLONG nextRouteCheck = GetTickCount64() + routeCheckMs;
	for (;;) {
		const DWORD event = WaitForMultipleObjects(2, events, FALSE, routeCheckMs);
		if (event == WAIT_OBJECT_0) break;
		if (event == WAIT_FAILED) { hr = HRESULT_FROM_WIN32(GetLastError()); break; }

		// The old endpoint may keep rendering after Windows changes the default.
		// Also check on timeout in case an invalidated endpoint stops signaling.
		const ULONGLONG now = GetTickCount64();
		if (now >= nextRouteCheck) {
			ComPtr<IMMDevice> current;
			DeviceId currentId;
			hr = devices.GetDefaultAudioEndpoint(eRender, eConsole, &current);
			if (SUCCEEDED(hr)) hr = current->GetId(&currentId.value);
			if (FAILED(hr) || std::wcscmp(currentId.value, endpointId.value) != 0) break;
			nextRouteCheck = now + routeCheckMs;
		}

		UINT32 queued = 0;
		hr = client->GetCurrentPadding(&queued);
		if (FAILED(hr)) break;
		if (queued >= capacity) continue;
		const UINT32 frames = capacity - queued;
		hr = render->GetBuffer(frames, &data);
		if (FAILED(hr)) break;
		Mix(reinterpret_cast<int16_t*>(data), frames, stereoFallback);
		hr = render->ReleaseBuffer(frames, 0);
		if (FAILED(hr)) break;
	}
	client->Stop();
	{
		std::lock_guard<std::mutex> lock(ringLock);
		connected = false;
		head = count = 0;
		priming = true;
	}
	if (FAILED(hr)) LOG_ERROR("WASAPI: playback device stopped (0x%08X)", unsigned(hr));
	// A failed render is retried after a delay. A route change can reopen immediately.
	return FAILED(hr) ? S_FALSE : S_OK;
}
