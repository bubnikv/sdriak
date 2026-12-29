#define ENET_IMPLEMENTATION
#include "qmxserver_enet.h"

#include "qmxserver_client.h"

#include <algorithm>
#include <cstring>
#include <volk/volk.h>

namespace qmxserver {
    namespace {
        using namespace std::chrono_literals;
        constexpr int kPollMs = 20;
        constexpr auto kConnectTimeout = 5s;
        // A tune unacknowledged this long is reported as overdue. ENet keeps
        // resending it and disconnects a peer that stops acknowledging, which
        // goes through the reconnect path. That happens after
        // ENET_PEER_TIMEOUT_MINIMUM on a fast link, so the report must come
        // well before it.
        constexpr auto kTuneOverdue = 3s;
        static_assert(kTuneOverdue + 1s < std::chrono::milliseconds(ENET_PEER_TIMEOUT_MINIMUM));
        using Packet = std::unique_ptr<ENetPacket, decltype(&enet_packet_destroy)>;
    }

    class Client::Connection {
    public:
        ~Connection() {
            if (peer) { enet_peer_disconnect_now(peer, 0); }
            if (host) { enet_host_destroy(host); }
        }

        bool connect(const std::string& hostname, uint16_t port, const std::atomic<bool>& cancelled) {
            ENetAddress address{};
            if (enet_address_set_host(&address, hostname.c_str()) != 0) {
                throw std::runtime_error("Could not resolve the QMX Server hostname");
            }
            if (cancelled) { return false; }
            address.port = port;

            host = enet_host_create(nullptr, 1, 2, 0, 0);
            if (!host) { throw std::runtime_error("Could not create the QMX Server ENet host"); }
            peer = enet_host_connect(host, &address, 2, 0);
            if (!peer) { throw std::runtime_error("Could not start the QMX Server connection"); }

            const auto deadline = Clock::now() + kConnectTimeout;
            while (!cancelled && Clock::now() < deadline) {
                ENetEvent event{};
                const int status = enet_host_service(host, &event, kPollMs);
                if (status < 0) { throw std::runtime_error("QMX Server connection failed"); }
                if (status == 0) { continue; }
                switch (event.type) {
                case ENET_EVENT_TYPE_CONNECT:
                    if (event.peer->channelCount <= kCatChannel) {
                        throw std::runtime_error("QMX Server did not open the CAT channel");
                    }
                    return !cancelled;
                case ENET_EVENT_TYPE_DISCONNECT:
                case ENET_EVENT_TYPE_DISCONNECT_TIMEOUT:
                    throw std::runtime_error("QMX Server disconnected during connection");
                case ENET_EVENT_TYPE_RECEIVE:
                    enet_packet_destroy(event.packet);
                    break;
                default:
                    break;
                }
            }
            if (cancelled) { return false; }
            throw std::runtime_error("QMX Server connection timed out");
        }

        ENetHost* host = nullptr;
        ENetPeer* peer = nullptr;

    private:
        EnetRuntime m_runtime;
    };

    Client::Client(std::unique_ptr<Connection> connection, Stream& output, const std::atomic<bool>& cancelled)
        : m_output(output), m_cancelled(cancelled), m_connection(std::move(connection)) {}

    Client::~Client() {
        {
            std::lock_guard lock(m_iqMutex);
            m_closing = true;
        }
        m_output.stopWriter();
        m_iqReady.notify_all();
        if (m_transportWorker.joinable()) { m_transportWorker.join(); }
        if (m_iqWorker.joinable()) { m_iqWorker.join(); }
    }

    std::unique_ptr<Client::Session> Client::openSession(std::string host, uint16_t port, std::shared_ptr<Stream> output) {
        return Session::open([host = std::move(host), port, output = std::move(output)]
                             (const std::atomic<bool>& cancelled) -> std::unique_ptr<Client> {
            auto connection = std::make_unique<Connection>();
            if (!connection->connect(host, port, cancelled)) { return nullptr; }

            auto client = std::unique_ptr<Client>(new Client(std::move(connection), *output, cancelled));
            output->clearWriteStop();
            client->m_iqWorker = std::thread(&Client::runIq, client.get());
            client->m_transportWorker = std::thread(&Client::runTransport, client.get());
            return client;
        });
    }

    bool Client::stopping() const {
        return m_cancelled || m_closing || m_failure.load() != nullptr;
    }

    void Client::fail(const char* reason) {
        {
            std::lock_guard lock(m_iqMutex);
            m_failure = reason;
        }
        m_output.stopWriter();
        m_iqReady.notify_all();
    }

    void Client::setFrequency(int64_t frequency) {
        std::lock_guard lock(m_tuneMutex);
        m_pendingFrequency = frequency;
    }

    bool Client::sendPendingFrequency() {
        if (m_frequencyInFlight) {
            if (Clock::now() >= m_tuneDeadline) { m_tuneOverdue = true; }
            return true;
        }

        std::optional<int64_t> frequency;
        {
            std::lock_guard lock(m_tuneMutex);
            frequency = std::exchange(m_pendingFrequency, std::nullopt);
        }
        if (!frequency) { return true; }

        const auto command = encodeFrequency(*frequency);
        Packet packet(enet_packet_create(command.data(), command.size(), ENET_PACKET_FLAG_RELIABLE), enet_packet_destroy);
        if (!packet) {
            fail("Could not create the QMX Server tune packet");
            return false;
        }
        packet->userData = this;
        packet->freeCallback = [](void* released) {
            const auto& sent = *static_cast<ENetPacket*>(released);
            auto& client = *static_cast<Client*>(sent.userData);
            client.m_frequencyInFlight = false;
            client.m_tuneOverdue = false;
            // ENet marks the reliable packet sent when it removes it on ACK.
            // This acknowledges transport delivery, not a hardware retune.
            if (sent.flags & ENET_PACKET_FLAG_SENT) { client.m_initialTuneDelivered = true; }
        };
        if (enet_peer_send(m_connection->peer, kCatChannel, packet.get()) != 0) {
            fail("QMX Server tune packet was rejected by ENet");
            return false;
        }
        packet.release(); // ENet owns the packet after a successful enqueue.
        m_frequencyInFlight = true;
        m_tuneDeadline = Clock::now() + kTuneOverdue;
        return true;
    }

    void Client::runTransport() {
        while (!stopping() && sendPendingFrequency()) {
            ENetEvent event{};
            const int status = enet_host_service(m_connection->host, &event, kPollMs);
            if (status < 0) { fail("QMX Server transport failed"); return; }
            if (status == 0) { continue; }

            switch (event.type) {
            case ENET_EVENT_TYPE_RECEIVE: {
                const Packet packet(event.packet, enet_packet_destroy);
                if (m_initialTuneDelivered && event.channelID == kIqChannel && packet->dataLength == sizeof(IqBlock)) {
                    enqueueIq(packet->data);
                }
                break;
            }
            case ENET_EVENT_TYPE_DISCONNECT:
                m_connectionLost = true;
                fail("QMX Server disconnected");
                return;
            case ENET_EVENT_TYPE_DISCONNECT_TIMEOUT:
                m_connectionLost = true;
                fail("QMX Server connection timed out");
                return;
            default:
                break;
            }
        }
    }

    void Client::enqueueIq(const uint8_t* data) {
        {
            std::lock_guard lock(m_iqMutex);
            if (m_iqCount == m_iqQueue.size()) {
                m_iqHead = (m_iqHead + 1) % m_iqQueue.size();
                --m_iqCount;
                m_droppedIq.fetch_add(1, std::memory_order_relaxed);
            }
            auto& block = m_iqQueue[(m_iqHead + m_iqCount) % m_iqQueue.size()];
            std::memcpy(block.data(), data, sizeof(IqBlock));
            ++m_iqCount;
        }
        m_iqReady.notify_one();
    }

    void Client::runIq() {
        IqBlock block;
        for (;;) {
            {
                std::unique_lock lock(m_iqMutex);
                m_iqReady.wait(lock, [this] { return stopping() || m_iqCount > 0; });
                if (stopping()) { return; }
                block = m_iqQueue[m_iqHead];
                m_iqHead = (m_iqHead + 1) % m_iqQueue.size();
                --m_iqCount;
            }
            for (int offset = 0; offset < kIqSamples; ) {
                if (stopping()) { return; }
                const int count = std::min(kIqSamples - offset, m_output.capacity());
                volk_16i_s32f_convert_32f(reinterpret_cast<float*>(m_output.writeBuf),
                                         block.data() + 2 * offset, 32768.0f, 2 * count);
                if (!m_output.swap(count)) { return; }
                m_receivedIq = true;
                offset += count;
            }
        }
    }
}
