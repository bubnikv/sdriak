#pragma once
#include "../block.h"
#include <atomic>
#define TEST_BUFFER_SIZE 32

// IMPORTANT: THIS IS TRASH AND MUST BE REWRITTEN IN THE FUTURE

namespace dsp::buffer {
    template <class T>
    class SampleFrameBuffer : public block {
        using base_type = block;
    public:
        SampleFrameBuffer() {}

        SampleFrameBuffer(stream<T>* in) { init(in); }

        ~SampleFrameBuffer() {
            if (!base_type::_block_init) { return; }
            base_type::stop();
            for (int i = 0; i < TEST_BUFFER_SIZE; i++) {
                buffer::free(buffers[i]);
            }
        }

        void init(stream<T>* in) {
            _in = in;

            // alloc() throws on OOM: null the table first so the cleanup below
            // (and the destructor) see a consistent state, and release whatever
            // was already taken rather than leaking it.
            for (int i = 0; i < TEST_BUFFER_SIZE; i++) { buffers[i] = NULL; }
            try {
                for (int i = 0; i < TEST_BUFFER_SIZE; i++) {
                    buffers[i] = buffer::alloc<T>(STREAM_BUFFER_SIZE);
                }
            }
            catch (...) {
                for (int i = 0; i < TEST_BUFFER_SIZE; i++) { buffer::free(buffers[i]); }
                throw;
            }

            base_type::registerInput(in);
            base_type::registerOutput(&out);
            base_type::_block_init = true;
        }

        void setInput(stream<T>* in) {
            assert(base_type::_block_init);
            std::lock_guard<std::recursive_mutex> lck(base_type::ctrlMtx);
            dsp::block::TempStop guard(this);
            base_type::unregisterInput(_in);
            _in = in;
            base_type::registerInput(_in);
        }

        void flush() {
            std::unique_lock lck(bufMtx);
            readCur = writeCur;
        }

        // The input worker and upstream writer must be quiescent.
        void discardUnreadInput() {
            _in->flush();
            flush();
        }

        int run() {
            // Wait for data
            int count = _in->read();
            if (count < 0) { return -1; }

            if (bypass) {
                memcpy(out.writeBuf, _in->readBuf, count * sizeof(T));
                _in->flush();
                if (!out.swap(count)) { return -1; }
                return count;
            }

            // Push it on the ring buffer
            {
                std::lock_guard<std::mutex> lck(bufMtx);
                memcpy(buffers[writeCur], _in->readBuf, count * sizeof(T));
                sizes[writeCur] = count;
                writeCur++;
                writeCur = ((writeCur) % TEST_BUFFER_SIZE);
            }
            cnd.notify_all();
            _in->flush();
            return count;
        }

        void worker() {
            while (true) {
                // Wait for data
                std::unique_lock lck(bufMtx);
                cnd.wait(lck, [this]() { return (((writeCur - readCur + TEST_BUFFER_SIZE) % TEST_BUFFER_SIZE) > 0) || stopWorker; });
                if (stopWorker) { break; }

                // Write one to output buffer and unlock in preparation to swap buffers
                int count = sizes[readCur];
                memcpy(out.writeBuf, buffers[readCur], count * sizeof(T));
                readCur++;
                readCur = ((readCur) % TEST_BUFFER_SIZE);
                lck.unlock();

                // Swap
                if (!out.swap(count)) { break; }
            }
        }

        stream<T> out;

        int writeCur = 0;
        int readCur = 0;

        // Changed by the UI while the input worker reads it.
        std::atomic<bool> bypass{false};

    private:
        void doStart() {
            base_type::workerThread = std::thread(&SampleFrameBuffer<T>::workerLoop, this);
            readWorkerThread = std::thread(&SampleFrameBuffer<T>::worker, this);
        }

        void doStop() {
            _in->stopReader();
            out.stopWriter();
            {
                // Under the lock, or the worker can miss the wake-up between
                // checking the flag and going to sleep.
                std::lock_guard<std::mutex> lck(bufMtx);
                stopWorker = true;
            }
            cnd.notify_all();

            if (base_type::workerThread.joinable()) { base_type::workerThread.join(); }
            if (readWorkerThread.joinable()) { readWorkerThread.join(); }

            _in->clearReadStop();
            out.clearWriteStop();
            stopWorker = false;
        }

        stream<T>* _in;

        std::thread readWorkerThread;
        std::mutex bufMtx;
        std::condition_variable cnd;
        T* buffers[TEST_BUFFER_SIZE];
        int sizes[TEST_BUFFER_SIZE];

        bool stopWorker = false;
    };
}
