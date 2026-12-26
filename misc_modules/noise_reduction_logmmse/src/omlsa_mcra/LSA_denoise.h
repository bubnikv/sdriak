#pragma once
#include "G_calculate.h"
#include <dsp/buffer/fftw.h>
#include <vector>

// Two half-overlapped frames at a time: window, spectrum, gain, inverse, window.
class LSA_denoise
{
public:
	// wlen: samples in both frames together, 3/2 of one frame. Throws when it
	// cannot allocate.
	void Initialize(short wlen);
	short Denoise_process(const short* data_in, short* data_out, int blockInd);

private:
	struct Spectrum { std::vector<float> re, im; };  // bins 0 to m_frame/2

	G_calculate Gc;
	int m_hop = 0;
	int m_frame = 0;
	std::vector<float> m_window;
	Spectrum m_first, m_second;
	dsp::buffer::FFTWBuffer<fftwf_complex> m_time, m_freq;
	dsp::buffer::FFTWPlan m_forward, m_inverse;
};
