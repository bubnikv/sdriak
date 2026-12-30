#pragma once
#include <memory>
#include"LSA_denoise.h"
// pInBuffer: input staging buffer, allocated by the caller; sized for the largest single read
// pOutBuffer: output staging buffer, allocated by the caller; sized as pInBuffer plus one frame (frame max 4096)
class Datablock_Read{
public:
	Datablock_Read(int sample_rate,int MaxDataLen);
	// returns a status value; if negative an error occurred and the caller should skip denoising and return to its main loop
	short Data_procese(short* pInBuffer, short* pOutBuffer,int read_length, int& out_length);

	short m_derr_code = 0;  // -17..-18 LSA_denoise, -50..-51 Datablock_Read
	int m_maxdata;
	short m_inc, m_wlen, m_inc_move;
	int m_blockInd;  // running frame index; a short would wrap within minutes
	short m_wlen15;
	int m_sample_rate,m_data_rest_length ;
	std::unique_ptr<short[]> m_data_in;
	std::unique_ptr<short[]> m_data_storage;
	std::unique_ptr<float[]> m_process_storage;
	std::unique_ptr<short[]> m_data_resize;
	std::unique_ptr<float[]> m_DoubDataBuffer;
	std::unique_ptr<float[]> m_data_out;
	LSA_denoise LSA;
	void Initial(int MaxDataLen);  // throws when it cannot allocate

};

