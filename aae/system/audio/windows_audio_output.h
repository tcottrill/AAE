// AAE - Another Arcade Emulator. GNU GPL v3 or later.
#pragma once

#include <windows.h>
#include <mmdeviceapi.h>
#include <propidl.h>
#include <mmreg.h>
#include <array>
#include <cmath>
#include <cstdint>
#include <string>
#include <vector>

namespace win_audio {

struct EndpointInfo {
	std::string name;
	int formFactor = -1;
};

inline EndpointInfo QueryEndpoint(IMMDevice* device)
{
	// Local property keys avoid an INITGUID dependency.
	constexpr PROPERTYKEY kFriendlyName =
		{ { 0xa45c254e, 0xdf1c, 0x4efd, { 0x80, 0x20, 0x67, 0xd1, 0x46, 0xa8, 0x50, 0xe0 } }, 14 };
	constexpr PROPERTYKEY kFormFactor =
		{ { 0x1da5d803, 0xd492, 0x4edd, { 0x8c, 0x23, 0xe0, 0xc0, 0xff, 0xee, 0x7f, 0x0e } }, 0 };
	EndpointInfo info;
	IPropertyStore* props = nullptr;
	if (!device || FAILED(device->OpenPropertyStore(STGM_READ, &props))) return info;

	PROPVARIANT value;
	PropVariantInit(&value);
	if (SUCCEEDED(props->GetValue(kFriendlyName, &value)) && value.vt == VT_LPWSTR && value.pwszVal) {
		char utf8[512] = {};
		if (WideCharToMultiByte(CP_UTF8, 0, value.pwszVal, -1, utf8, sizeof(utf8) - 1, nullptr, nullptr) > 0)
			info.name = utf8;
	}
	PropVariantClear(&value);
	PropVariantInit(&value);
	if (SUCCEEDED(props->GetValue(kFormFactor, &value)) && value.vt == VT_UI4)
		info.formFactor = static_cast<int>(value.ulVal);
	PropVariantClear(&value);
	props->Release();
	return info;
}

inline const char* FormFactorName(int formFactor)
{
	switch (formFactor) {
	case Speakers:                  return "Speakers";
	case LineLevel:                 return "LineLevel";
	case Headphones:                return "Headphones";
	case Headset:                   return "Headset";
	case SPDIF:                     return "S/PDIF";
	case DigitalAudioDisplayDevice: return "HDMI/DisplayPort";
	case RemoteNetworkDevice:       return "RemoteNetwork";
	case UnknownDigitalPassthrough: return "UnknownDigital";
	default:                        return "unknown";
	}
}

enum class OutputMode { Soundbar, Stereo, Native };

struct OutputPolicy {
	OutputMode mode;
	const char* reason;
	bool digital;
	bool headphones;
};

inline OutputPolicy ResolveOutput(const EndpointInfo& endpoint, int speakers, int hdmiKey, int audioOut)
{
	const bool digital = endpoint.formFactor == DigitalAudioDisplayDevice || endpoint.formFactor == SPDIF;
	const bool headphones = endpoint.formFactor == Headphones || endpoint.formFactor == Headset;
	if (hdmiKey == 1)
		return { OutputMode::Soundbar, audioOut == 1 ? "forced by audio_output=soundbar" : "forced by hdmi_passthrough=1", digital, headphones };
	if (hdmiKey == -1 && digital)
		return { OutputMode::Soundbar, "endpoint is a digital HDMI/S-PDIF output", digital, headphones };
	if (speakers == 2)
		return { OutputMode::Stereo, audioOut == 3 ? "forced by audio_output=stereo" : "forced by speakers=2", digital, headphones };
	return { OutputMode::Native, audioOut == 2 ? "audio_output=surround, device layout" : "device layout", digital, headphones };
}

enum Role : uint8_t { Left, Right, Center, Lfe, SurroundLeft, SurroundRight, SurroundCenter };

inline Role RoleOfSpeaker(DWORD bit)
{
	switch (bit) {
	case SPEAKER_FRONT_LEFT: case SPEAKER_FRONT_LEFT_OF_CENTER: return Left;
	case SPEAKER_FRONT_RIGHT: case SPEAKER_FRONT_RIGHT_OF_CENTER: return Right;
	case SPEAKER_LOW_FREQUENCY: return Lfe;
	case SPEAKER_BACK_LEFT: case SPEAKER_SIDE_LEFT:
	case SPEAKER_TOP_FRONT_LEFT: case SPEAKER_TOP_BACK_LEFT: return SurroundLeft;
	case SPEAKER_BACK_RIGHT: case SPEAKER_SIDE_RIGHT:
	case SPEAKER_TOP_FRONT_RIGHT: case SPEAKER_TOP_BACK_RIGHT: return SurroundRight;
	case SPEAKER_BACK_CENTER: case SPEAKER_TOP_CENTER:
	case SPEAKER_TOP_FRONT_CENTER: case SPEAKER_TOP_BACK_CENTER: return SurroundCenter;
	default: return Center;
	}
}

// WAVEFORMATEXTENSIBLE interleaves channels in increasing speaker-bit order.
inline bool ResolveRoles(DWORD mask, uint32_t channels, Role* roles)
{
	uint32_t bits = 0;
	for (DWORD remaining = mask; remaining; remaining &= remaining - 1) ++bits;
	if (bits != channels) {
		constexpr DWORD stereo = SPEAKER_FRONT_LEFT | SPEAKER_FRONT_RIGHT;
		constexpr DWORD back = SPEAKER_BACK_LEFT | SPEAKER_BACK_RIGHT;
		constexpr DWORD surround = stereo | back | SPEAKER_FRONT_CENTER | SPEAKER_LOW_FREQUENCY;
		switch (channels) {
		case 2: mask = stereo; break;
		case 4: mask = stereo | back; break;
		case 6: mask = surround; break;
		case 8: mask = surround | SPEAKER_SIDE_LEFT | SPEAKER_SIDE_RIGHT; break;
		default: return false;
		}
	}
	uint32_t channel = 0;
	for (DWORD bit = 1; bit; bit <<= 1)
		if (mask & bit) roles[channel++] = RoleOfSpeaker(bit);
	return true;
}

class SurroundUpmix {
public:
	bool Configure(DWORD mask, uint32_t channels, uint32_t rate)
	{
		m_channels = 0;
		if (channels < 3 || channels > m_roles.size() || !rate || !ResolveRoles(mask, channels, m_roles.data()))
			return false;
		m_channels = channels;
		m_delay.assign((size_t(rate) * 12 / 1000 + 1) * 2, 0.0f);
		m_position = 0;
		m_lfe = 0.0f;
		m_lfeCoefficient = 1.0f - std::exp(-2.0f * 3.14159265f * 120.0f / float(rate));
		m_left = 0;
		m_right = 1;
		for (uint32_t channel = channels; channel-- > 0;) {
			if (m_roles[channel] == Left) m_left = channel;
			if (m_roles[channel] == Right) m_right = channel;
		}
		return true;
	}

	uint32_t LeftIndex() const { return m_left; }
	uint32_t RightIndex() const { return m_right; }

	// Add center, low-pass LFE and delayed ambience. Preserve front samples and
	// audio already routed directly to the other channels.
	void Apply(float* interleaved, uint32_t frames)
	{
		if (m_channels == 0) return;
		const size_t slots = m_delay.size() / 2;
		for (uint32_t index = 0; index < frames; ++index) {
			float* frame = interleaved + size_t(index) * m_channels;
			const float left = frame[m_left], right = frame[m_right];
			const float mono = 0.5f * (left + right);
			float* delay = m_delay.data() + m_position * 2;
			const float difference = delay[0], ambience = delay[1];
			delay[0] = 0.5f * (left - right);
			delay[1] = 0.5f * mono;
			m_position = m_position + 1 == slots ? 0 : m_position + 1;
			m_lfe += m_lfeCoefficient * (mono - m_lfe);

			for (uint32_t channel = 0; channel < m_channels; ++channel) {
				switch (m_roles[channel]) {
				case Left: case Right: break;
				case Center:         frame[channel] += mono; break;
				case Lfe:            frame[channel] += m_lfe; break;
				case SurroundLeft:   frame[channel] += difference + ambience; break;
				case SurroundRight:  frame[channel] += -difference + ambience; break;
				case SurroundCenter: frame[channel] += ambience; break;
				}
			}
		}
	}

private:
	std::array<Role, 8> m_roles{};
	std::vector<float> m_delay;
	size_t m_position = 0;
	float m_lfe = 0.0f, m_lfeCoefficient = 0.0f;
	uint32_t m_channels = 0, m_left = 0, m_right = 1;
};

class StereoCaptureFold {
public:
	void Configure(DWORD mask, uint32_t channels)
	{
		m_channels = channels;
		m_gains = {};
		if (channels == 1) {
			m_gains[0] = { 1.0f, 1.0f };
			return;
		}
		std::array<Role, 8> roles{ Left, Right, Center, Lfe, SurroundLeft, SurroundRight, SurroundLeft, SurroundRight };
		const uint32_t foldedChannels = channels < roles.size() ? channels : static_cast<uint32_t>(roles.size());
		ResolveRoles(mask, foldedChannels, roles.data());
		constexpr float kMinus3dB = 0.70710678f;
		for (uint32_t channel = 0; channel < foldedChannels; ++channel) {
			switch (roles[channel]) {
			case Left: m_gains[channel] = { 1.0f, 0.0f }; break;
			case Right: m_gains[channel] = { 0.0f, 1.0f }; break;
			case Center: case SurroundCenter: m_gains[channel] = { kMinus3dB, kMinus3dB }; break;
			case SurroundLeft: m_gains[channel] = { kMinus3dB, 0.0f }; break;
			case SurroundRight: m_gains[channel] = { 0.0f, kMinus3dB }; break;
			case Lfe: break;
			}
		}
	}

	void Apply(const float* interleaved, int16_t* stereo, uint32_t frames, float gain = 1.0f) const
	{
		const uint32_t channels = m_channels < m_gains.size() ? m_channels : static_cast<uint32_t>(m_gains.size());
		for (uint32_t frame = 0; frame < frames; ++frame) {
			float left = 0.0f, right = 0.0f;
			for (uint32_t channel = 0; channel < channels; ++channel) {
				left += interleaved[channel] * m_gains[channel][0];
				right += interleaved[channel] * m_gains[channel][1];
			}
			*stereo++ = ToPcm16(left * gain);
			*stereo++ = ToPcm16(right * gain);
			interleaved += m_channels;
		}
	}

private:
	static int16_t ToPcm16(float sample)
	{
		constexpr float knee = 0.875f;
		constexpr float fold = 0.125f;
		const float amplitude = std::fabs(sample);
		if (amplitude > knee)
			sample = std::copysign(knee + fold * std::tanh((amplitude - knee) / fold), sample);
		return static_cast<int16_t>(sample * 32767.0f);
	}

	uint32_t m_channels = 0;
	std::array<std::array<float, 2>, 8> m_gains{};
};

} // namespace win_audio
