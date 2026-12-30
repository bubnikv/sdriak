#include "network_client.h"

#include <dsp/buffer/buffer.h>
#include <volk/volk.h>

#include <algorithm>
#include <cstring>

namespace network_source {
    namespace {
        constexpr int CONNECT_TIMEOUT_MS = 5000;
        constexpr int READ_POLL_MS = 25;
        constexpr int MAX_DATAGRAM = 65536;
    }

    int sampleSize(SampleType type) {
        switch (type) {
        case SampleType::Int8: return 2 * sizeof(int8_t);
        case SampleType::Int16: return 2 * sizeof(int16_t);
        case SampleType::Int32: return 2 * sizeof(int32_t);
        case SampleType::Float32: return 2 * sizeof(float);
        }
        return 2 * sizeof(float);
    }

    Client::Client(std::shared_ptr<net::Socket> socket, const Settings& settings, Stream& output, const std::atomic<bool>& cancelled)
        : m_socket(std::move(socket)), m_udp(settings.udp), m_type(settings.type), m_sampleRate(settings.sampleRate),
          m_output(output), m_cancelled(cancelled), m_worker(&Client::run, this) {}

    Client::~Client() {
        m_closing = true;
        m_output.stopWriter();
        m_worker.join();
    }

    void Client::run() {
        // The previous session may have left the stream stopped. A stop that
        // came before this call is seen in stopped(), a later one in swap().
        m_output.clearWriteStop();
        if (stopped()) {
            m_output.stopWriter();
            return;
        }

        const int blockBytes = dsp::sourceBlockSize(m_sampleRate, m_output) * sampleSize(m_type);
        const int bufferSize = m_udp ? MAX_DATAGRAM : blockBytes;
        uint8_t* buffer = nullptr;
        try {
            buffer = dsp::buffer::alloc<uint8_t>(bufferSize);
            receive(buffer, bufferSize, blockBytes);
        }
        catch (...) {
            m_error = "Could not process the received samples";
        }
        if (buffer) { dsp::buffer::free(buffer); }
    }

    void Client::receive(uint8_t* buffer, int bufferSize, int blockBytes) {
        const int size = sampleSize(m_type);
        int buffered = 0;
        while (!stopped()) {
            const int count = m_socket->recv(buffer + buffered, bufferSize - buffered, false, READ_POLL_MS);
            const bool open = m_socket->isOpen();
            if (stopped()) { return; }
            if (count > 0) { buffered += count; }

            // UDP publishes each datagram. TCP publishes full blocks, or what
            // there is when the sender pauses or closes.
            const bool filling = !m_udp && open && count > 0 && buffered < blockBytes;
            if (!filling && buffered >= size) {
                const int samples = buffered / size;
                if (!publish(buffer, samples)) { return; }
                m_receivedIq = true;
                // The start of the next sample. A datagram cannot continue one.
                const int used = samples * size;
                buffered -= used;
                std::memmove(buffer, buffer + used, buffered);
            }
            if (m_udp) { buffered = 0; }

            if (!open) {
                m_error = m_udp ? "The UDP socket failed" : "The server closed the connection";
                return;
            }
            if (count < 0) {
                m_error = "Could not receive samples";
                return;
            }
        }
    }

    bool Client::publish(const uint8_t* data, int samples) {
        const int size = sampleSize(m_type);
        while (samples > 0) {
            const int count = std::min(samples, m_output.capacity());
            auto* out = reinterpret_cast<float*>(m_output.writeBuf);
            switch (m_type) {
            case SampleType::Int8:
                volk_8i_s32f_convert_32f(out, reinterpret_cast<const int8_t*>(data), 128.0f, count * 2);
                break;
            case SampleType::Int16:
                volk_16i_s32f_convert_32f(out, reinterpret_cast<const int16_t*>(data), 32768.0f, count * 2);
                break;
            case SampleType::Int32:
                volk_32i_s32f_convert_32f(out, reinterpret_cast<const int32_t*>(data), 2147483647.0f, count * 2);
                break;
            case SampleType::Float32:
                std::memcpy(out, data, size_t(count) * size);
                break;
            }
            if (!m_output.swap(count)) { return false; }
            data += size_t(count) * size;
            samples -= count;
        }
        return true;
    }

    std::unique_ptr<Session> openSession(Settings settings, std::shared_ptr<Client::Stream> output) {
        return Session::open([settings = std::move(settings), output = std::move(output)](const std::atomic<bool>& cancelled) -> std::unique_ptr<Client> {
            std::shared_ptr<net::Socket> socket;
            if (settings.udp) {
                const auto local = net::resolveAddress(settings.host, settings.port, CONNECT_TIMEOUT_MS);
                if (cancelled) { return nullptr; }
                socket = net::openudp(net::Address(net::IP_t{0}, settings.port), local, true);
            }
            else { socket = net::connect(settings.host, settings.port, CONNECT_TIMEOUT_MS); }
            if (cancelled) { return nullptr; }
            return std::make_unique<Client>(std::move(socket), settings, *output, cancelled);
        });
    }
}
