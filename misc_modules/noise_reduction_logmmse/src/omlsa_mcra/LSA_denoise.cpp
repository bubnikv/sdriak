#include "LSA_denoise.h"
#include <algorithm>
#include <cmath>

// Fixed-point scale of the magnitudes in G_calculate
static constexpr float kScale = 64.0f;

static short toSample(float v)
{
	return (short)std::lrintf(std::clamp(v, -32768.0f, 32767.0f));
}

void LSA_denoise::Initialize(short wlen)
{
	m_hop = wlen / 3;
	m_frame = m_hop * 2;
	m_window.resize(m_frame);
	for (int i = 0; i < m_frame; i++)
		m_window[i] = (float)sqrt(0.5 - 0.5 * cos(2.0 * M_PI * (i + 1) / (m_frame + 1)));
	for (Spectrum* s : { &m_first, &m_second }) {
		s->re.resize(m_hop + 1);
		s->im.resize(m_hop + 1);
	}
	m_time.allocate(m_frame);
	m_freq.allocate(m_frame);
	m_forward.planDFT1D(m_frame, m_time, m_freq, FFTW_FORWARD);
	m_inverse.planDFT1D(m_frame, m_freq, m_time, FFTW_BACKWARD);
	Gc.Initialize(m_frame);
}

short LSA_denoise::Denoise_process(const short* data_in, short* data_out, int blockInd)
{
	if (data_in == NULL) return -17;
	if (data_out == NULL) return -18;

	const float* __restrict window = m_window.data();
	float* __restrict time = (float*)m_time.get();
	float* __restrict freq = (float*)m_freq.get();
	float* __restrict re1 = m_first.re.data();
	float* __restrict im1 = m_first.im.data();
	float* __restrict re2 = m_second.re.data();
	float* __restrict im2 = m_second.im.data();

	// Both frames are real, so one complex transform serves the two of them.
	for (int i = 0; i < m_frame; i++) {
		time[2 * i] = data_in[i] * window[i] * kScale;
		time[2 * i + 1] = data_in[i + m_hop] * window[i] * kScale;
	}
	fftwf_execute(m_forward);
	re1[0] = freq[0];
	im1[0] = 0;
	re2[0] = freq[1];
	im2[0] = 0;
	for (int k = 1; k <= m_hop; k++) {
		const float* a = freq + 2 * k;
		const float* b = freq + 2 * (m_frame - k);
		re1[k] = (a[0] + b[0]) * 0.5f;
		im1[k] = (a[1] - b[1]) * 0.5f;
		re2[k] = (a[1] + b[1]) * 0.5f;
		im2[k] = (b[0] - a[0]) * 0.5f;
	}

	Gc.G_calculate_process(re1, im1, blockInd);
	Gc.G_calculate_process(re2, im2, blockInd + 1);

	// first + i * second: the inverse has the first frame in its real part and
	// the second one in its imaginary part.
	freq[0] = re1[0];
	freq[1] = re2[0];
	for (int k = 1; k <= m_hop; k++) {
		float* a = freq + 2 * k;
		float* b = freq + 2 * (m_frame - k);
		b[0] = re1[k] + im2[k];
		b[1] = re2[k] - im1[k];
		a[0] = re1[k] - im2[k];
		a[1] = im1[k] + re2[k];
	}
	fftwf_execute(m_inverse);

	const float scale = 1.0f / (kScale * m_frame);
	for (int i = 0; i < m_frame; i++) data_out[i] += toSample(time[2 * i] * window[i] * scale);
	for (int i = 0; i < m_frame; i++) data_out[i + m_hop] += toSample(time[2 * i + 1] * window[i] * scale);
	return 0;
}
