//==========================================================================
// AAE - Another Arcade Emulator
// Copyright (C) 2026 Tim Cottrill - GNU GPL v3 or later.
//==========================================================================
//==============================================================================
// voice_mixer.cpp -- see voice_mixer.h.
//
// No OS calls. Pure arithmetic, so the Teensy target can reuse it verbatim.
//==============================================================================
#include "voice_mixer.h"

#include <algorithm>
#include <cmath>
#include <cstddef>

void VoiceMixer::Configure(uint32_t outChannels, uint32_t outRate, bool widenMono)
{
	std::lock_guard<std::mutex> g(m_lock);
	m_outChannels = outChannels ? outChannels : 2;
	m_outRate     = outRate ? outRate : 44100;
	m_width.configure(widenMono && m_outChannels == 2, m_outRate);
}

void VoiceMixer::SetMasterVolume(float linear)
{
	std::lock_guard<std::mutex> g(m_lock);
	m_master = std::clamp(linear, 0.0f, 1.0f);
}

float VoiceMixer::GetMasterVolume() const
{
	std::lock_guard<std::mutex> g(m_lock);
	return m_master;
}

SoftVoice* VoiceMixer::Create()
{
	std::lock_guard<std::mutex> g(m_lock);
	m_voices.push_back(std::make_unique<SoftVoice>());
	return m_voices.back().get();
}

void VoiceMixer::Destroy(SoftVoice* v)
{
	if (!v) return;
	// Move the voice out under the lock and free it after: its sample copy
	// can be large, and the audio thread waits on m_lock while it is freed.
	std::unique_ptr<SoftVoice> doomed;
	{
		std::lock_guard<std::mutex> g(m_lock);
		for (auto it = m_voices.begin(); it != m_voices.end(); ++it) {
			if (it->get() == v) {
				doomed = std::move(*it);
				m_voices.erase(it);
				break;
			}
		}
	}
}

bool VoiceMixer::SetStereoMatrix(SoftVoice& v, uint32_t srcChannels, uint32_t dstChannels,
                                 const float* matrix,
                                 const uint32_t* dstSpeakerBits, uint32_t dstBitCount)
{
	if (!matrix || srcChannels == 0 || dstChannels == 0) return false;
	if (srcChannels != v.channels || srcChannels > SoftVoice::kMaxMatrixSrc) return false;

	constexpr float kM3dB = 0.70710678f;
	float g[2][SoftVoice::kMaxMatrixSrc] = {};

	for (uint32_t d = 0; d < dstChannels; ++d) {
		// Weight of device channel d on the stereo bus's L and R.
		float wl = 0.0f, wr = 0.0f;
		uint32_t bit;
		if (dstSpeakerBits)
			bit = (d < dstBitCount) ? dstSpeakerBits[d] : 0u;
		else
			bit = (d == 0) ? 0x1u : (d == 1) ? 0x2u : 0u;

		switch (bit) {
		case 0x1:     case 0x40:                            wl = 1.0f;               break; // FL, FLC
		case 0x2:     case 0x80:                            wr = 1.0f;               break; // FR, FRC
		case 0x4:                                           wl = wr = kM3dB;         break; // FC
		case 0x10:    case 0x200:  case 0x1000: case 0x8000:  wl = kM3dB;            break; // BL SL TFL TBL
		case 0x20:    case 0x400:  case 0x4000: case 0x20000: wr = kM3dB;            break; // BR SR TFR TBR
		case 0x100:   case 0x800:  case 0x2000: case 0x10000: wl = wr = kM3dB;       break; // BC TC TFC TBC
		default:                                                                     break; // LFE, unknown
		}
		if (wl == 0.0f && wr == 0.0f) continue;

		for (uint32_t s = 0; s < srcChannels; ++s) {
			const float m = matrix[(size_t)srcChannels * d + s];
			g[0][s] += m * wl;
			g[1][s] += m * wr;
		}
	}

	for (uint32_t d = 0; d < 2; ++d)
		std::copy_n(g[d], srcChannels, v.outGain[d]);
	v.hasMatrix = true;
	return true;
}

bool VoiceMixer::SetOutputMatrix(SoftVoice& v, uint32_t srcChannels, uint32_t dstChannels,
                                 const float* matrix)
{
	if (!matrix || !srcChannels || srcChannels != v.channels ||
	    srcChannels > SoftVoice::kMaxMatrixSrc || !dstChannels ||
	    dstChannels > SoftVoice::kMaxMatrixDst) return false;
	for (uint32_t d = 0; d < dstChannels; ++d)
		std::copy_n(matrix + size_t(d) * srcChannels, srcChannels, v.outGain[d]);
	v.hasMatrix = true;
	return true;
}

namespace {

// One source sample as signed 16-bit scale. 8-bit PCM is UNSIGNED (0..255,
// center 128), which is what the WAV format and the sample loader produce.
inline float ReadSample(const SoftVoice& v, size_t frame, uint32_t ch)
{
	const size_t si = frame * v.channels + ch;
	if (v.bitsPerSample == 16)
		return (float)reinterpret_cast<const int16_t*>(v.data.data())[si];
	return (float)(((int32_t)v.data[si] - 128) * 256);
}

// Catmull-Rom cubic, the same kernel as mixer.cpp's catmull_rom_scalar (used
// by cubic_interpolation_16_into at sample load). At x == 0 it returns p1
// exactly, so a voice at step 1.0 plays its source samples bit for bit.
inline double CatmullRom(double p0, double p1, double p2, double p3, double x)
{
	const double a0 = -0.5 * p0 + 1.5 * p1 - 1.5 * p2 + 0.5 * p3;
	const double a1 = 1.0 * p0 - 2.5 * p1 + 2.0 * p2 - 0.5 * p3;
	const double a2 = -0.5 * p0 + 0.5 * p2;
	return ((a0 * x + a1) * x + a2) * x + p1;
}

} // namespace

void VoiceMixer::MixInto(int16_t* out, uint32_t frames)
{
	if (!out || frames == 0) return;

	std::lock_guard<std::mutex> g(m_lock);

	Accumulate(frames);
	const size_t samples = (size_t)frames * m_outChannels;
	for (size_t i = 0; i < samples; ++i) {
		const int32_t s = (int32_t)(m_acc[i] * m_master);
		out[i] = (int16_t)std::clamp(s, -32768, 32767);
	}
}

float VoiceMixer::MixIntoFloat(float* out, uint32_t frames)
{
	std::lock_guard<std::mutex> g(m_lock);
	if (!out || frames == 0) return m_master;

	Accumulate(frames);
	const size_t samples = (size_t)frames * m_outChannels;
	for (size_t i = 0; i < samples; ++i)
		out[i] = m_acc[i] * (1.0f / 32768.0f);
	return m_master;
}

void VoiceMixer::Accumulate(uint32_t frames)
{
	const size_t samples = (size_t)frames * m_outChannels;

	// Accumulate in 32-bit so summed voices cannot wrap before the final
	// clamp. The buffer is a member rather than a local so the feed thread
	// does not allocate once per period.
	m_acc.assign(samples, 0);
	const bool widen = m_width.enabled();
	if (widen) m_mono.assign(frames, 0);

	for (auto& vp : m_voices) {
		SoftVoice* v = vp.get();
		if (!v->playing || v->data.empty()) continue;

		const uint32_t bytesPerSample = v->bitsPerSample / 8;
		if (bytesPerSample == 0 || v->channels == 0) continue;

		const size_t totalFrames = v->data.size() / ((size_t)bytesPerSample * v->channels);
		if (totalFrames == 0) continue;

		// Sample-rate conversion and the voice's own frequency ratio, combined
		// into one step. This path carries WAV samples (sample_start), and
		// sample_set_freq / mixer_sweep_frequency pitch them, so it
		// interpolates (Catmull-Rom) rather than taking the nearest sample,
		// which aliased audibly. Chips never come through here; they ride the
		// streaming path.
		const double step = ((double)v->sampleRate / (double)m_outRate) * (double)v->freqRatio;

		const bool useMatrix = v->hasMatrix && v->channels <= SoftVoice::kMaxMatrixSrc;
		// What the widener sees of a mono voice: the mid of its L/R send, the
		// same 0.5*(L+R) the Windows widen bus takes. 1.0 for the default
		// (and the only matrix mixer.cpp builds for mono, L = R = 1).
		const float monoMid = useMatrix ? 0.5f * (v->outGain[0][0] + v->outGain[1][0]) : 1.0f;

		for (uint32_t f = 0; f < frames; ++f) {
			size_t idx = (size_t)v->position;

			if (idx >= totalFrames) {
				if (v->looping && !v->exitLoopReq) {
					// Keep the fractional overshoot so a pitched loop stays
					// seamless. At step 1.0 this is exactly 0, as before.
					v->position = std::fmod(v->position, (double)totalFrames);
					idx = (size_t)v->position;
					if (idx >= totalFrames) { v->position = 0.0; idx = 0; }
				} else {
					// One-shot finished, or a loop asked to stop at the end of
					// its current pass. Dropping buffersQueued to 0 is what
					// tells mixer.cpp the channel has drained.
					v->playing     = false;
					v->exitLoopReq = false;
					v->position    = 0.0;
					if (v->buffersQueued) --v->buffersQueued;
					break;
				}
			}

			const double frac = v->position - (double)idx;

			// Neighbor frames: wrap while the voice will loop again, hold the
			// first/last sample otherwise.
			const bool wraps = v->looping && !v->exitLoopReq;
			auto neighbor = [&](ptrdiff_t off) -> size_t {
				const ptrdiff_t n = (ptrdiff_t)totalFrames;
				ptrdiff_t i = (ptrdiff_t)idx + off;
				if (wraps) {
					i %= n;
					if (i < 0) i += n;
				} else {
					if (i < 0) i = 0;
					if (i >= n) i = n - 1;
				}
				return (size_t)i;
			};
			const size_t i0 = neighbor(-1), i2 = neighbor(1), i3 = neighbor(2);

			// Interpolated source frame, one value per source channel.
			float src[SoftVoice::kMaxMatrixSrc];
			const uint32_t nsrc = std::min(v->channels, SoftVoice::kMaxMatrixSrc);
			for (uint32_t s = 0; s < nsrc; ++s) {
				const float p1 = ReadSample(*v, idx, s);
				if (frac == 0.0) {
					src[s] = p1;   // exact source sample, no arithmetic
				} else {
					src[s] = (float)CatmullRom(ReadSample(*v, i0, s), p1,
					                           ReadSample(*v, i2, s), ReadSample(*v, i3, s), frac);
				}
			}

			for (uint32_t c = 0; c < m_outChannels; ++c) {
				float sample;
				if (useMatrix && c < SoftVoice::kMaxMatrixDst) {
					sample = 0.0f;
					for (uint32_t s = 0; s < nsrc; ++s)
						sample += src[s] * v->outGain[c][s];
				} else {
					// Without an explicit matrix, ordinary mono and stereo
					// samples feed the fronts. The master handles surround fill.
					if (m_outChannels == 1 && nsrc == 2) sample = 0.5f * (src[0] + src[1]);
					else if (nsrc == 1 && c < 2) sample = src[0];
					else sample = c < nsrc ? src[c] : 0.0f;
				}

				const int32_t contribution = (int32_t)(sample * v->gain);
				m_acc[(size_t)f * m_outChannels + c] += contribution;
			}

			// Only mono voices feed the HDMI widener; genuine stereo is never processed.
			if (widen && v->channels == 1)
				m_mono[f] += (int32_t)(src[0] * monoMid * v->gain);

			v->position += step;
		}
	}

	if (widen) {
		for (uint32_t f = 0; f < frames; ++f) {
			int dl, dr;
			m_width.process(m_mono[f], dl, dr);
			m_acc[2 * f]     += dl;
			m_acc[2 * f + 1] += dr;
		}
	}
}
