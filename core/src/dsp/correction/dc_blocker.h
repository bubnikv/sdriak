#pragma once
#include <cmath>
#include "../processor.h"

namespace dsp::correction {
    template<class T>
    class DCBlocker : public Processor<T, T> {
        using base_type = Processor<T, T>;
    public:
        DCBlocker() {}

        DCBlocker(stream<T>* in, double rate) { init(in, rate); }

        DCBlocker(stream<T>* in, double rate, double samplerate) { init(in, rate, samplerate); }

        void init(stream<T>* in, double rate) {
            _rate = rate;
            if constexpr (std::is_same_v<T, float>) {
                offset = 0.0f;
            }
            else if constexpr (std::is_same_v<T, complex_t> || std::is_same_v<T, stereo_t>) {
                offset = { 0.0f, 0.0f };
            }
            else {
                static_assert(dependent_false_v<T>, "Unsupported sample type");
            }
            base_type::init(in);
        }

        void init(stream<T>* in, double rate, double samplerate) {
            init(in, rate / samplerate);
        }

        void setRate(double rate) {
            assert(base_type::_block_init);
            std::lock_guard<std::recursive_mutex> lck(base_type::ctrlMtx);
            _rate = rate;
        }

        void setRate(double rate, double samplerate)  {
            setRate(rate / samplerate);
        }

        void reset() {
            assert(base_type::_block_init);
            std::lock_guard<std::recursive_mutex> lck(base_type::ctrlMtx);
            dsp::block::TempStop guard(this);
            if constexpr (std::is_same_v<T, float>) {
                offset = 0.0f;
            }
            else if constexpr (std::is_same_v<T, complex_t> || std::is_same_v<T, stereo_t>) {
                offset = { 0.0f, 0.0f };
            }
            else {
                static_assert(dependent_false_v<T>, "Unsupported sample type");
            }
        }

        // TODO: Add back the const
        // IN-PLACE: safe (in == out).
        int process(int count, T* in, T* out) {
            for (int i = 0; i < count; i++) {
                out[i] = in[i] - offset;
                offset += out[i] * _rate;
            }
            // A non-finite sample must not outlast its block.
            if (!isFinite(offset)) { offset = T{}; }
            return count;
        }

        virtual int run() {
            int count = base_type::_in->read();
            if (count < 0) { return -1; }

            process(count, base_type::_in->readBuf, base_type::out.writeBuf);

            base_type::_in->flush();
            if (!base_type::out.swap(count)) { return -1; }
            return count;
        }

    protected:
        static bool isFinite(const T& v) {
            if constexpr (std::is_same_v<T, float>) { return std::isfinite(v); }
            else if constexpr (std::is_same_v<T, complex_t>) { return std::isfinite(v.re) && std::isfinite(v.im); }
            else { return std::isfinite(v.l) && std::isfinite(v.r); }
        }

        float _rate;
        T offset;
    };
}