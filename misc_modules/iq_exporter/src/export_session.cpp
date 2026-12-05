#include "export_session.h"

#include <dsp/buffer/buffer.h>
#include <utils/net.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstring>
#include <utility>

namespace iq_exporter {
    namespace {
        using Clock = std::chrono::steady_clock;
        using namespace std::chrono_literals;
        constexpr int kAcceptPollMs = 25;
        constexpr auto kSendPoll = 5ms;
        constexpr auto kPeerProbeInterval = 100ms;
        constexpr int kConnectTimeoutMs = 5000;

        int bytesPerSample(SampleType type) {
            switch (type) {
            case SAMPLE_TYPE_INT8:    return sizeof(int8_t) * 2;
            case SAMPLE_TYPE_INT16:   return sizeof(int16_t) * 2;
            case SAMPLE_TYPE_INT32:   return sizeof(int32_t) * 2;
            case SAMPLE_TYPE_FLOAT32: return sizeof(dsp::complex_t);
            }
            return 0;
        }

        class PacketWriter {
        public:
            explicit PacketWriter(const ExportSession::Settings& settings)
                : m_protocol(settings.protocol), m_type(settings.sampleType), m_size(settings.packetSize),
                  m_sampleSize(bytesPerSample(m_type)) {
                if (m_sampleSize == 0 || m_size < m_sampleSize || m_size > ExportSession::kMaxPacketSize
                    || m_size % m_sampleSize != 0) {
                    throw std::runtime_error("Invalid IQ export packet size or sample format");
                }
                m_buffer.allocate(m_size);
            }

            void reset() {
                m_fill = 0;
                m_sent = 0;
            }

            // A short TCP write keeps the packet in flight. A UDP send
            // consumes one whole datagram, including when the socket is full.
            bool flush(net::Socket& socket, uint64_t& dropped) {
                if (m_fill != m_size) { return true; }
                const int count = socket.send(m_buffer.get() + m_sent, m_size - m_sent);
                if (m_protocol == PROTOCOL_UDP) {
                    if (count != m_size) { dropped += m_size / m_sampleSize; }
                }
                else {
                    if (count > 0) { m_sent += count; }
                    if (m_sent != m_size) { return false; }
                }
                reset();
                return true;
            }

            uint64_t write(net::Socket& socket, const dsp::complex_t* samples, int count, uint64_t first,
                           const std::atomic<bool>& cancelled) {
                uint64_t dropped = 0;
                if (m_fill != 0 && first != m_nextSample) {
                    // A dropped input block is a discontinuity. Discard
                    // the unsent prefix rather than joining across the gap.
                    dropped = m_fill / m_sampleSize;
                    reset();
                }
                m_nextSample = first;
                while (count > 0 && !cancelled && socket.isOpen()) {
                    const int n = std::min(count, (m_size - m_fill) / m_sampleSize);
                    convert(m_buffer.get() + m_fill, samples, n);
                    m_fill += n * m_sampleSize;
                    m_nextSample += n;
                    count -= n;
                    samples += n;
                    if (!flush(socket, dropped)) { break; }
                }
                return dropped + count;
            }

        private:
            void convert(uint8_t* dst, const dsp::complex_t* src, int count) const {
                const auto* floats = reinterpret_cast<const float*>(src);
                switch (m_type) {
                case SAMPLE_TYPE_INT8:
                    volk_32f_s32f_convert_8i(reinterpret_cast<int8_t*>(dst), floats, 128.0f, count * 2);
                    break;
                case SAMPLE_TYPE_INT16:
                    volk_32f_s32f_convert_16i(reinterpret_cast<int16_t*>(dst), floats, 32768.0f, count * 2);
                    break;
                case SAMPLE_TYPE_INT32:
                    volk_32f_s32f_convert_32i(reinterpret_cast<int32_t*>(dst), floats, 2147483647.0f, count * 2);
                    break;
                case SAMPLE_TYPE_FLOAT32:
                    std::memcpy(dst, src, count * sizeof(dsp::complex_t));
                    break;
                }
            }

            const Protocol m_protocol;
            const SampleType m_type;
            const int m_size;
            const int m_sampleSize;
            dsp::buffer::Buffer<uint8_t> m_buffer;
            int m_fill = 0;
            int m_sent = 0;
            uint64_t m_nextSample = 0;
        };
    }

    class ExportSession::InputQueue {
    public:
        static constexpr int kBlockSamples = 4096;

        struct Block {
            std::array<dsp::complex_t, kBlockSamples> samples;
            int count;
            uint64_t first;
        };

        // Single producer and consumer. The producer copies at most eight
        // blocks per call, then drops the tail. Only the network worker
        // packetizes or uses sockets.
        int push(const dsp::complex_t* samples, int count, uint64_t first) {
            auto tail = m_tail.load(std::memory_order_relaxed);
            const auto available = m_blocks.size() - (tail - m_head.load(std::memory_order_acquire));
            int queued = 0;
            for (size_t slots = 0; slots < available && queued < count; ++slots) {
                auto& block = m_blocks[tail % m_blocks.size()];
                block.count = std::min(kBlockSamples, count - queued);
                block.first = first + queued;
                std::memcpy(block.samples.data(), samples + queued, block.count * sizeof(dsp::complex_t));
                queued += block.count;
                m_tail.store(++tail, std::memory_order_release);
            }
            return queued;
        }

        const Block* front() const {
            const auto head = m_head.load(std::memory_order_relaxed);
            if (head == m_tail.load(std::memory_order_acquire)) { return nullptr; }
            return &m_blocks[head % m_blocks.size()];
        }

        void pop() {
            m_head.store(m_head.load(std::memory_order_relaxed) + 1, std::memory_order_release);
        }

    private:
        std::array<Block, 8> m_blocks;
        std::atomic<uint64_t> m_head{0};
        std::atomic<uint64_t> m_tail{0};
    };

    ExportSession::ExportSession(Settings settings) : m_settings(std::move(settings)) {}

    void ExportSession::cancel() {
        m_cancelled = true;
        m_inputReady.notify_one();
    }

    void ExportSession::consume(const dsp::complex_t* samples, int count) {
        if (count <= 0 || m_cancelled) { return; }
        const auto first = m_inputPosition;
        m_inputPosition += count;
        if (auto input = std::atomic_load(&m_input)) {
            const auto queued = input->push(samples, count, first);
            if (queued != count) { m_dropped.fetch_add(count - queued, std::memory_order_relaxed); }
            if (queued != 0) { m_inputReady.notify_one(); }
        }
    }

    void ExportSession::run() {
        if (m_cancelled) { return; }
        try {
            serve();
        }
        catch (const std::exception& e) {
            if (!m_cancelled) {
                m_error = e.what();
                m_status = Status::Failed;
            }
        }
        std::atomic_store(&m_input, std::shared_ptr<InputQueue>{});
    }

    void ExportSession::serve() {
        PacketWriter writer(m_settings);
        const auto& settings = m_settings;
        std::shared_ptr<net::Listener> listener;
        std::shared_ptr<net::Socket> socket;
        std::shared_ptr<InputQueue> input;
        Clock::time_point nextProbe{};
        const auto attach = [&](std::shared_ptr<net::Socket> peer) {
            socket = std::move(peer);
            writer.reset();
            input = std::make_shared<InputQueue>();
            std::atomic_store(&m_input, input);
            nextProbe = Clock::now() + kPeerProbeInterval;
            m_status = settings.protocol == PROTOCOL_UDP ? Status::Sending : Status::Connected;
        };

        if (settings.protocol == PROTOCOL_TCP_CLIENT) {
            auto peer = net::connect(settings.host, settings.port, kConnectTimeoutMs);
            if (m_cancelled) { return; }
            attach(std::move(peer));
        }
        else {
            const auto address = net::resolveAddress(settings.host, settings.port, kConnectTimeoutMs);
            if (m_cancelled) { return; }
            if (settings.protocol == PROTOCOL_TCP_SERVER) {
                listener = net::listen(address);
                m_status = Status::Listening;
            }
            else {
                auto peer = net::openudp(address, net::Address(net::IP_t{0}, 0), true);
                if (!peer->setNonblocking()) { throw std::runtime_error("Could not configure the IQ export UDP socket"); }
                attach(std::move(peer));
            }
        }

        while (!m_cancelled) {
            if (listener) {
                auto peer = listener->accept(nullptr, socket ? net::NONBLOCKING : kAcceptPollMs);
                if (m_cancelled) { return; }
                if (!listener->listening()) { throw std::runtime_error("IQ export listener stopped"); }
                if (peer) { attach(std::move(peer)); }
                if (!socket) { continue; }
            }

            if (settings.protocol != PROTOCOL_UDP && Clock::now() >= nextProbe) {
                uint8_t ignored;
                socket->recv(&ignored, 1, false, net::NONBLOCKING);
                nextProbe = Clock::now() + kPeerProbeInterval;
            }
            if (!socket->isOpen()) {
                std::atomic_store(&m_input, std::shared_ptr<InputQueue>{});
                input.reset();
                socket.reset();
                if (!listener) {
                    if (settings.protocol == PROTOCOL_UDP) { throw std::runtime_error("IQ export UDP send failed"); }
                    m_status = Status::Closed;
                    return;
                }
                m_status = Status::Listening;
                continue;
            }

            uint64_t dropped = 0;
            if (writer.flush(*socket, dropped)) {
                if (const auto* block = input->front()) {
                    dropped += writer.write(*socket, block->samples.data(), block->count, block->first, m_cancelled);
                    input->pop();
                    if (dropped != 0) { m_dropped.fetch_add(dropped, std::memory_order_relaxed); }
                    continue;
                }
            }
            if (dropped != 0) { m_dropped.fetch_add(dropped, std::memory_order_relaxed); }

            // Notification is an optimization. A finite poll also progresses
            // partial TCP writes and detects peer loss with no DSP input.
            std::unique_lock lock(m_waitMutex);
            m_inputReady.wait_for(lock, kSendPoll);
        }
    }
}
