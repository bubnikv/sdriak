#include "export_session.h"

#include <dsp/buffer/buffer.h>
#include <dsp/stream.h>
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

            // Packetizes until the input is used up or a TCP packet stays in
            // flight. consumed reports how many input samples were taken.
            // Returns the samples discarded at a gap in the input.
            uint64_t write(net::Socket& socket, const dsp::complex_t* samples, int count, uint64_t first,
                           const std::atomic<bool>& cancelled, int& consumed) {
                uint64_t dropped = 0;
                consumed = 0;
                if (m_fill != 0 && first != m_nextSample) {
                    // A dropped input block is a discontinuity. Discard
                    // the unsent prefix rather than joining across the gap.
                    dropped = m_fill / m_sampleSize;
                    reset();
                }
                m_nextSample = first;
                while (consumed < count && !cancelled && socket.isOpen()) {
                    const int n = std::min(count - consumed, (m_size - m_fill) / m_sampleSize);
                    convert(m_buffer.get() + m_fill, samples + consumed, n);
                    m_fill += n * m_sampleSize;
                    m_nextSample += n;
                    consumed += n;
                    if (!flush(socket, dropped)) { break; }
                }
                return dropped;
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
        // Two of the largest stream blocks, so one block can be on the wire
        // while the next is queued. Pages are committed only when written.
        static constexpr size_t kCapacity = 2 * size_t(STREAM_BUFFER_SIZE);
        static constexpr size_t kSegments = 64;

        // One accepted input block. start is the producer's running sample
        // index, so a segment can wrap at the end of the ring.
        struct Segment {
            uint64_t first;
            uint64_t start;
            int count;
        };

        InputQueue() : m_samples(int(kCapacity)) {}

        // Single producer and consumer. The producer keeps the head of a block
        // that does not fit and drops its tail. Only the network worker
        // packetizes or uses sockets.
        int push(const dsp::complex_t* samples, int count, uint64_t first) {
            const auto tail = m_tail.load(std::memory_order_relaxed);
            if (tail - m_head.load(std::memory_order_acquire) == kSegments) { return 0; }
            const auto used = m_produced - m_consumed.load(std::memory_order_acquire);
            const int queued = int(std::min<uint64_t>(uint64_t(count), kCapacity - used));
            if (queued == 0) { return 0; }

            const size_t offset = size_t(m_produced % kCapacity);
            const size_t contiguous = std::min<size_t>(size_t(queued), kCapacity - offset);
            std::memcpy(m_samples.get() + offset, samples, contiguous * sizeof(dsp::complex_t));
            std::memcpy(m_samples.get(), samples + contiguous, (size_t(queued) - contiguous) * sizeof(dsp::complex_t));
            m_segments[tail % kSegments] = {first, m_produced, queued};
            m_produced += uint64_t(queued);
            m_tail.store(tail + 1, std::memory_order_release);
            return queued;
        }

        const Segment* front() const {
            const auto head = m_head.load(std::memory_order_relaxed);
            if (head == m_tail.load(std::memory_order_acquire)) { return nullptr; }
            return &m_segments[head % kSegments];
        }

        const dsp::complex_t* data(uint64_t start) const { return m_samples.get() + start % kCapacity; }
        static int contiguous(uint64_t start, int count) {
            return int(std::min<uint64_t>(uint64_t(count), kCapacity - start % kCapacity));
        }

        // Consumer only. Releases the first count samples of the front
        // segment and retires the segment once it is used up.
        void advance(int count) {
            if (count <= 0) { return; }
            const auto head = m_head.load(std::memory_order_relaxed);
            auto& segment = m_segments[head % kSegments];
            segment.first += uint64_t(count);
            segment.start += uint64_t(count);
            segment.count -= count;
            m_consumed.store(segment.start, std::memory_order_release);
            if (segment.count == 0) { m_head.store(head + 1, std::memory_order_release); }
        }

    private:
        dsp::buffer::Buffer<dsp::complex_t> m_samples;
        std::array<Segment, kSegments> m_segments{};
        uint64_t m_produced = 0; // Producer only.
        std::atomic<uint64_t> m_consumed{0};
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
                if (const auto* segment = input->front()) {
                    // Write up to the end of the ring. A full TCP socket keeps
                    // the rest of the segment queued for the next pass.
                    const int part = InputQueue::contiguous(segment->start, segment->count);
                    int consumed = 0;
                    dropped += writer.write(*socket, input->data(segment->start), part, segment->first, m_cancelled, consumed);
                    input->advance(consumed);
                    if (dropped != 0) { m_dropped.fetch_add(dropped, std::memory_order_relaxed); }
                    if (consumed != 0) { continue; }
                    dropped = 0;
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
