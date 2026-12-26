#ifdef _WIN32
#ifndef _WINSOCKAPI_
#define _WINSOCKAPI_    // stops windows.h including winsock.h
#endif
#endif

#include "G_calculate.h"
#include"SearchChart.h"
#include<algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>

using namespace std;

G_calculate::G_calculate()
{
}
short G_calculate::Initialize(int wlen) {
	m_lwlen = wlen ;
	m_linc = m_lwlen >> 1;
	m_linc_move = log(m_linc) / log(2);
	N_wlen1 = m_lwlen + 1;
	m_num_mag = 128;       // 2^7
	m_num_mag_pow = 16384; // 2^14
	m_num_mag_pow2 = 268435456; //2^28
	m_amp_para_double = 14;
	m_snpramin = 0.03*m_num_mag_pow;
	m_cosen_max = 0.8*m_num_mag_pow;  // %:0.1 : 10
	m_cosen_min = 0.1*m_num_mag_pow;  // :0.1:10  
	m_cosen_pmax = 5 * m_num_mag_pow;			// experiments show it must exceed 1.3; no definite upper bound
	m_cosen_pmin = 1 * m_num_mag_pow;			// best between 1.0 and 1.1
	m_cosen_max_min = log(8) *m_num_mag_pow;
	m_w_global = 8; m_wt_global = 17;

	m_abs_Y = new int[m_lwlen];
	if (!m_abs_Y) {
		return -21;
	}
	m_init_S = new int[m_lwlen];
	if (!m_init_S) {
		return -23;
	}
	m_Gh1 = new int[m_lwlen];
	if (!m_Gh1) {
		return -24;
	}
	m_q = new int[m_lwlen];
	if (!m_q) {
		return -25;
	}
	m_pp = new int[m_lwlen];
	if (!m_pp) {
		return -26;
	}
	m_G = new int[m_lwlen];
	if (!m_G) {
		return -27;
	}

	m_cosen_local = new int[m_lwlen];
	if (!m_cosen_local) {
		return -31;
	}
	m_cosen_global = new int[m_lwlen];
	if (!m_cosen_local) {
		return -32;
	}
	m_plocal = new int[m_lwlen];
	if (!m_cosen_local) {
		return -33;
	}
	m_pglobal = new int[m_lwlen];
	if (!m_cosen_local) {
		return -34;
	}
	m_h_global = new short[m_wt_global];
	if (!m_cosen_local) {
		return -35;
	}
	m_old_cosen = new int[m_lwlen];
	if (!m_cosen_local) {
		return -36;
	}
	m_cosen = new int[m_lwlen];
	if (!m_cosen_local) {
		return -37;
	}
	m_lamda_d = new int[N_wlen1];
	if (!m_lamda_d) {
		return -38;
	}
	m_integra = new int[m_lwlen];
	if (!m_integra) {
		return -39;
	}
	m_init_S_min = new int[m_lwlen];
	if (!m_init_S_min) {
		return -40;
	}
	m_init_S_tmp = new int[m_lwlen];
	if (!m_init_S_tmp) {
		return -41;
	}
	m_init_p1 = new int[m_lwlen];
	if (!m_init_p1) {
		return -42;
	}
	m_post_SNR = new int[m_lwlen];
	if (!m_post_SNR) {
		return -45;
	}
	m_pr_SNR = new int[m_lwlen];
	if (!m_pr_SNR) {
		return -46;
	}
	m_E_pr_SNR = new int[m_lwlen];
	if (!m_E_pr_SNR) {
		return -47;
	}
	m_v = new int[m_lwlen];
	if (!m_v) {
		return -48;
	}
	
	m_smooth.resize(m_linc + 1);

	for (int i = 1; i < (m_wt_global + 1); ++i)  //2^28=268435456 
		m_h_global[i - 1] = (0.5 - 0.5 * cos(2.0 * M_PI*(i) / (m_wt_global + 1))) * 16384;//2^14=16384

	for (int i = 0; i < m_lwlen; i++) 
		m_pr_SNR[i] = 0.98*m_num_mag_pow;

	memset(m_old_cosen, 0, sizeof(int)*m_lwlen);
	memset(m_cosen, 0, sizeof(int)*m_lwlen);

	return 0;
}

void G_calculate::NoiseEstimation(int blockInd)
{
	int p;
	int L;
	// for the first 10 frames use a smaller L to speed up noise tracking
	if (blockInd >= 10) {
		L = 50;
	}
	else {
		L = 1;
		if (blockInd == 0) {
			for (int i = 0; i <= m_linc; i++) {
				m_init_S[i] = m_abs_Y[i];  // initialize from the first frame magnitudes
				m_init_S_min[i] = m_init_S[i];
				m_init_S_tmp[i] = m_init_S[i];
				m_lamda_d[i] = m_init_S[i];
			}
			memset(m_init_p1, 0, sizeof(int)*(m_linc + 1));
		}
	}

	if ((blockInd + 1) % L == 0) {
		for (int k = 0; k <= m_linc; k++) {
			m_init_S_min[k] = min(m_init_S_tmp[k], m_init_S[k]);
			m_init_S_tmp[k] = m_init_S[k];
		}
	}

	for (int k = 0; k <= m_linc; k++)
	{
		m_init_S[k] = (m_init_S[k] >> 1) + (m_init_S[k] >> 2) + (m_init_S[k] >> 4) + (m_abs_Y[k] >> 3) + (m_abs_Y[k] >> 4);
		m_init_S_min[k] = min(m_init_S_min[k], m_init_S[k]);   // parameter L sets the resolution of the local-minimum search
		m_init_S_tmp[k] = min(m_init_S_tmp[k], m_init_S[k]);

		if (m_init_S[k] > (m_init_S_min[k] >> 2) + (m_init_S_min[k] << 1))
			p = m_num_mag_pow;
		else
			p = 0;

		m_init_p1[k] = (m_init_p1[k] >> 2) + (p >> 1) + (p >> 2);
		m_lamda_d[k] = ((int64_t)((m_lamda_d[k] >> 1) + (m_lamda_d[k] >> 2) + (m_lamda_d[k] >> 3) + (m_lamda_d[k] >> 4) + (m_abs_Y[k] >> 4))
			*(m_num_mag_pow - m_init_p1[k]) + (int64_t)m_lamda_d[k] * m_init_p1[k]) >> m_amp_para_double;
		m_lamda_d[m_lwlen - k] = m_lamda_d[k];
	}
}
// Speech probability of a smoothed SNR, logarithmic between the limits (25)
int G_calculate::probability(int snr, double logMin) const
{
	if (snr <= m_cosen_min) return 0;
	if (snr >= m_cosen_max) return m_num_mag_pow;
	return m_num_mag_pow2 * (log(snr) - logMin) / m_cosen_max_min;
}

void G_calculate::SpeechAbsenceEstm()
{
	unsigned long long sum = 0;
	int p_frame, mu, cosen_peak;
	int old_cosen_frame = 0, cosen_frame = 0;  // Q14, far above short in loud frames

	for (int k = 0; k <= (m_linc + m_w_global); k++) {   // needed by the calculations below
		m_cosen[k] = (m_old_cosen[k] >> 1) + (m_old_cosen[k] >> 2) + (m_E_pr_SNR[k] >> 2);
	}

	const int n = m_linc + 1;
	const int half = m_w_global;
	const int* __restrict cosen = m_cosen;

	// Local average over three bins
	m_cosen_local[0] = cosen[0];
	for (int k = 1; k < n; k++)
		m_cosen_local[k] = (cosen[k - 1] + (cosen[k] << 1) + cosen[k + 1]) >> 2;

	// Global average over a window of 2*half+1 bins; bins at the edge stay as they are.
	// The outer loop runs over the window, so that the inner one vectorizes.
	double* __restrict smooth = m_smooth.data();
	std::fill(smooth, smooth + n, 0.0);
	for (int j = 0; j < 2 * half + 1; j++) {
		const double weight = m_h_global[j];
		const int* __restrict src = cosen + 2 * half - j;
		double* __restrict dst = smooth + half;
		for (int k = 0; k < n - half; k++) dst[k] += weight * src[k];
	}
	for (int k = 0; k < half; k++) m_cosen_global[k] = cosen[k];
	for (int k = half; k < n; k++) m_cosen_global[k] = (int)(smooth[k] * (1 / 16384.0)) / (half + 1);

	const double logMin = log(m_cosen_min);
	for (int k = 0; k < n; k++) {
		m_plocal[k] = probability(m_cosen_local[k], logMin);
		m_pglobal[k] = probability(m_cosen_global[k], logMin);
		sum += cosen[k];
	}

	cosen_frame = sum >> m_linc_move; //10000
	sum = 0;
	cosen_peak = std::min(std::max(cosen_frame, m_cosen_pmin), m_cosen_pmax);//10000

	if (cosen_frame <= ((cosen_peak * m_cosen_min) >> m_amp_para_double))   // (27)
		mu = 0;
	else if (cosen_frame >= ((cosen_peak * m_cosen_max) >> m_amp_para_double))
		mu = m_num_mag_pow;
	else
		mu = m_num_mag_pow * log(cosen_frame  * m_num_mag_pow / cosen_peak / m_cosen_min) / log(m_cosen_max / m_cosen_min);

	if (cosen_frame > m_cosen_min)
	{
		if (cosen_frame > old_cosen_frame)
			p_frame = m_num_mag_pow;
		else
		{
			p_frame = mu;  // rarely taken; for extremely poor SNR conditions
		}
	}
	else
	{
		p_frame = 0;
	}
	for (int k = 0; k <= m_linc; k++)
	{
		m_q[k] = m_num_mag_pow - ((int64_t)m_plocal[k] * m_pglobal[k] * p_frame >> 28);//10000
		m_q[k] = min<int>(m_q[k], 0.95*m_num_mag_pow);
		m_old_cosen[k] = m_cosen[k];
		if (k > 0) { m_old_cosen[m_lwlen - k] = m_old_cosen[k]; }  // bin 0 has no mirror
	}
}
// Short loops without branches or 64-bit integers, so that the compiler can
// vectorize them. double holds every intermediate product; results that could
// exceed int are limited before the conversion.
void G_calculate::G_calculate_process(float* __restrict re, float* __restrict im, int blockInd)
{
	constexpr int kOne = 1 << 14;			// 1.0 in Q14
	constexpr int kSnrMax = 4096 << 14;
	constexpr double kFromQ14 = 1.0 / kOne;
	const int n = m_linc + 1;
	const int snrMin = m_snpramin;
	const int* __restrict noise = m_lamda_d;
	const int* __restrict q = m_q;
	int* __restrict mag = m_abs_Y;
	int* __restrict post = m_post_SNR;
	int* __restrict prev = m_pr_SNR;
	int* __restrict prior = m_E_pr_SNR;
	int* __restrict v = m_v;
	int* __restrict integral = m_integra;
	int* __restrict gh1 = m_Gh1;
	int* __restrict pp = m_pp;
	int* __restrict gain = m_G;

	for (int i = 0; i < n; i++) mag[i] = (int)sqrtf(re[i] * re[i] + im[i] * im[i]);
	NoiseEstimation(blockInd);

	// A posteriori SNR: (magnitude / noise)^2
	for (int i = 0; i < n; i++) {
		const double ratio = mag[i] * (double)kOne / (noise[i] > 1 ? noise[i] : 1);
		const int limited = (int)(ratio < 64.0 * kOne ? ratio : 64.0 * kOne);
		post[i] = (int)((double)limited * limited * kFromQ14);
	}
	// A priori SNR, decision directed: 7/8 of the previous output, 1/8 of this frame
	for (int i = 0; i < n; i++) {
		const int excess = post[i] > kOne ? post[i] - kOne : 0;
		const int e = (prev[i] >> 1) + (prev[i] >> 2) + (prev[i] >> 3) + (excess >> 3);
		const int limited = e > snrMin ? e : snrMin;
		prior[i] = limited < kSnrMax ? limited : kSnrMax;
	}
	for (int i = 1; i < n; i++) prior[m_lwlen - i] = prior[i];  // bin 0 has no mirror
	// v = prior * post / (1 + prior) in Q24, within the range of the lookup tables
	for (int i = 0; i < n; i++) {
		const double x = (double)prior[i] * post[i] * 1024.0 / (kOne + prior[i]);
		const double limited = x < (double)(15 << 24) ? x : (double)(15 << 24);
		v[i] = (int)(limited > 1678.0 ? limited : 1678.0);
	}
	for (int i = 0; i < n; i++) integral[i] = expintpow_solution(v[i]);  // exp(expint(v) / 2), Q14
	for (int i = 0; i < n; i++) {
		const double x = (double)prior[i] * integral[i] / (kOne + prior[i]);
		gh1[i] = (int)(x < 70.0 * kOne ? x : 70.0 * kOne);
	}

	SpeechAbsenceEstm();

	// Speech presence probability
	for (int i = 0; i < n; i++) integral[i] = subexp_solution(v[i]);  // exp(-v), Q14
	for (int i = 0; i < n; i++) {
		const int inverse = kOne + (int)((double)(kOne + prior[i]) * integral[i] * q[i] / ((double)kOne * (kOne - q[i])));
		const int p = (int)((double)kOne * kOne / inverse);
		pp[i] = p < kOne ? p : kOne;
	}
	for (int i = 0; i < n; i++) gain[i] = Gvalue_solution(gh1[i], pp[i]);

	// SNR of the output, for the next frame
	for (int i = 0; i < n; i++) {
		const double x = (double)gain[i] * mag[i] * kFromQ14;
		const int out = (int)(x < 2147483647.0 ? x : 2147483647.0);
		const double ratio = out * (double)m_num_mag / (noise[i] > 1 ? noise[i] : 1);
		const int limited = (int)(ratio < 8192.0 ? ratio : 8192.0);  // squared: kSnrMax
		prev[i] = limited * limited;
	}
	for (int i = 0; i < n; i++) {
		const float g = gain[i] * (float)kFromQ14;
		re[i] *= g;
		im[i] *= g;
	}
}

G_calculate::~G_calculate()
{
	delete[] m_abs_Y;
	delete[] m_init_S;
	delete[] m_init_S_min;
	delete[] m_init_S_tmp;
	delete[] m_init_p1;
	delete[] m_post_SNR;
	delete[] m_pr_SNR;
	delete[] m_E_pr_SNR;
	delete[] m_v;
	delete[] m_integra;
	delete[] m_Gh1;
	delete[] m_q;
	delete[] m_pp;

	delete[] m_G;

	delete[] m_cosen_local;
	delete[] m_cosen_global;
	delete[] m_plocal;
	delete[] m_pglobal;
	delete[] m_h_global;
	delete[] m_cosen;
	delete[] m_old_cosen;
	delete[] m_lamda_d;
}
