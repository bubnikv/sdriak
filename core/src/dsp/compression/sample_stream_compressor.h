#pragma once
#include <algorithm>
#include <cmath>
#include "../processor.h"
#include "pcm_type.h"

namespace dsp::compression {
    class SampleStreamCompressor : public Processor<complex_t, uint8_t> {
        using base_type = Processor<complex_t, uint8_t>;
    public:
        SampleStreamCompressor() {}

        SampleStreamCompressor(stream<complex_t>* in, PCMType pcmType) { init(in, pcmType); }

        void init(stream<complex_t>* in, PCMType pcmType) {
            _pcmType = pcmType;

            // Set the output buffer size to the max size of a complex buffer + 8 bytes for the header
            out.setBufferSize(STREAM_BUFFER_SIZE*sizeof(complex_t) + 8);

            base_type::init(in);
        }

        void setPCMType(PCMType pcmType) {
            assert(base_type::_block_init);
            std::lock_guard<std::recursive_mutex> lck(base_type::ctrlMtx);
            dsp::block::TempStop guard(this);
            _pcmType = pcmType;
        }

        inline static int process(int count, PCMType pcmType, const complex_t* in, uint8_t* out) {
            uint16_t* compressionType = (uint16_t*)out;
            uint16_t* sampleType = (uint16_t*)&out[2];
            float* scaler = (float*)&out[4];
            void* dataBuf = &out[8];

            // Write options and leave blank space for compression
            *compressionType = 0;
            *sampleType = pcmType;

            // If type is float32, no compression is needed
            if (pcmType == PCMType::PCM_TYPE_F32) {
                *scaler = 0;
                memcpy(dataBuf, in, count * sizeof(complex_t));
                return 8 + (count * sizeof(complex_t));
            }

            // Scale by the largest magnitude. The largest signed value would clip
            // every block whose strongest peak is negative.
            const float maxVal = peakMagnitude((const float*)in, count * 2);
            *scaler = maxVal;

            // Convert to the right type and send it out (sign bit determines pcm type)
            if (pcmType == PCMType::PCM_TYPE_I8) {
                volk_32f_s32f_convert_8i((int8_t*)dataBuf, (float*)in, 128.0f / maxVal, count * 2);
                return 8 + (count * sizeof(int8_t) * 2);
            }
            else if (pcmType == PCMType::PCM_TYPE_I16) {
                volk_32f_s32f_convert_16i((int16_t*)dataBuf, (float*)in, 32768.0f / maxVal, count * 2);
                return 8 + (count * sizeof(int16_t) * 2);
            }

            return count;
        }

        int run() {
            int count = base_type::_in->read();
            if (count < 0) { return -1; }

            int outCount = process(count, _pcmType, base_type::_in->readBuf, base_type::out.writeBuf);

            // Swap if some data was generated
            base_type::_in->flush();
            if (outCount) {
                if (!base_type::out.swap(outCount)) { return -1; }
            }
            return outCount;
        }

    protected:
        PCMType _pcmType;

    private:
        // Largest absolute value, or 1 for a silent block so that it can still
        // be divided by. The four running maxima are independent, so the
        // comparisons do not wait for each other.
        static float peakMagnitude(const float* x, int n) {
            // The VOLK kernels are 20 to 25 % slower than the loop below: 0.45 to
            // 0.48 against 0.37 to 0.41 ns per value (Intel N300, MSVC, VOLK 3.3;
            // not measured on ARM). They need two passes and also track the
            // index. index_min needs VOLK 2.5.1; Ubuntu 20.04 ships 2.2.1.
            //
            // uint32_t maxIdx = 0, minIdx = 0;
            // volk_32f_index_max_32u(&maxIdx, x, n);
            // volk_32f_index_min_32u(&minIdx, x, n);
            // const float peak = (std::max)(x[maxIdx], -x[minIdx]);
            float m0 = 0.0f, m1 = 0.0f, m2 = 0.0f, m3 = 0.0f;
            int i = 0;
            for (; i + 4 <= n; i += 4) {
                m0 = (std::max)(m0, std::fabs(x[i]));
                m1 = (std::max)(m1, std::fabs(x[i + 1]));
                m2 = (std::max)(m2, std::fabs(x[i + 2]));
                m3 = (std::max)(m3, std::fabs(x[i + 3]));
            }
            for (; i < n; i++) { m0 = (std::max)(m0, std::fabs(x[i])); }
            const float peak = (std::max)((std::max)(m0, m1), (std::max)(m2, m3));
            return peak > 0.0f ? peak : 1.0f;
        }
    };
}