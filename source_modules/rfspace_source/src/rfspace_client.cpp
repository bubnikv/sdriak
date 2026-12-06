#include "rfspace_client.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <volk/volk.h>

namespace rfspace {
    namespace {
        using Clock = std::chrono::steady_clock;
        using namespace std::chrono_literals;
        constexpr int kPollMs = 25;
        constexpr size_t kMaxPendingCommands = 128;
        constexpr uint64_t kRunComplex16 = RFSPACE_SAMP_FORMAT_COMPLEX | (RFSPACE_STATE_RUN << 8);
        constexpr uint64_t kIdle = RFSPACE_STATE_IDLE << 8;
        // A capture numbers its data packets from 0 and wraps from 65535 to
        // 1, so sequence 0 marks the start of a new capture. A run waits for
        // it so packets still in flight from the previous capture are not
        // published or taken as the new run's first IQ. A receiver that does
        // not restart its numbering is accepted after this long.
        constexpr auto kCaptureStartWait = 250ms;

        uint64_t readLE(const uint8_t* data, size_t size) {
            uint64_t value = 0;
            for (size_t i = 0; i < size; ++i) { value |= uint64_t(data[i]) << (8 * i); }
            return value;
        }

        void writeLE(uint8_t* data, size_t size, uint64_t value) {
            for (size_t i = 0; i < size; ++i) { data[i] = uint8_t(value >> (8 * i)); }
        }

        // The control worker is the only TCP writer. Finish partial writes
        // before starting the next wire message.
        void sendControl(net::Socket& socket, ControlItem item, H2TMessageType type,
                         uint64_t value = 0, size_t length = 0, bool channel = false) {
            std::array<uint8_t, 10> packet{};
            const size_t paramOffset = channel ? 5 : 4;
            const size_t size = paramOffset + length;
            writeLE(packet.data(), 2, size | (type << 13));
            writeLE(packet.data() + 2, 2, item);
            writeLE(packet.data() + paramOffset, length, value);
            const auto deadline = Clock::now() + 500ms;
            for (size_t offset = 0; offset < size;) {
                const int count = socket.send(packet.data() + offset, size - offset);
                if (count > 0) { offset += count; continue; }
                if (!socket.isOpen() || Clock::now() >= deadline) {
                    throw std::runtime_error("Could not send an RFSpace control command");
                }
                std::this_thread::sleep_for(2ms);
            }
        }

        void sendSetting(net::Socket& socket, ControlItem item, uint64_t value) {
            const size_t length = item == RFSPACE_CTRL_ITEM_NCO_FREQUENCY ? 5
                : (item == RFSPACE_CTRL_ITEM_STATE || item == RFSPACE_CTRL_ITEM_IQ_SAMP_RATE ? 4 : 1);
            sendControl(socket, item, RFSPACE_MSG_TYPE_H2T_SET_CTRL_ITEM, value, length, item != RFSPACE_CTRL_ITEM_STATE);
        }

        // Keep partial headers and bodies across short polls. A timeout never
        // discards part of an item or treats it as the next item's header.
        class ControlReader {
        public:
            bool read(net::Socket& socket, int pollMs) {
                const int count = socket.recv(m_bytes.data() + m_size, m_expected - m_size, false,
                                              pollMs == 0 ? net::NONBLOCKING : pollMs);
                if (!socket.isOpen()) { throw std::runtime_error("RFSpace closed the control connection"); }
                if (count < 0 && pollMs != 0) { throw std::runtime_error("Could not read RFSpace control data"); }
                if (count > 0) {
                    if (m_size == 0) { m_deadline = Clock::now() + std::chrono::milliseconds(RFSPACE_TIMEOUT_MS); }
                    m_size += count;
                }
                if (m_size == 2 && m_expected == 2) {
                    const auto header = readLE(m_bytes.data(), 2);
                    m_type = uint8_t(header >> 13);
                    m_expected = header & 0x1FFF;
                    if (m_expected == 0 && m_type >= RFSPACE_MSG_TYPE_T2H_DATA_ITEM_0) {
                        m_expected = RFSPACE_MAX_ITEM_SIZE;
                    }
                    if (m_expected < 2 || m_expected > m_bytes.size()) {
                        throw std::runtime_error("Invalid RFSpace control message length");
                    }
                }
                if (m_size != m_expected) {
                    if (m_size != 0 && Clock::now() >= m_deadline) {
                        throw std::runtime_error("Incomplete RFSpace control message timed out");
                    }
                    return false;
                }
                m_messageSize = m_size;
                m_size = 0;
                m_expected = 2;
                return true;
            }

            bool productId(DeviceID& id) const {
                if (m_type != RFSPACE_MSG_TYPE_T2H_SET_CTRL_ITEM_RESP || m_messageSize < 8
                    || readLE(m_bytes.data() + 2, 2) != RFSPACE_CTRL_ITEM_PROD_ID) { return false; }
                id = static_cast<DeviceID>(readLE(m_bytes.data() + 4, 4));
                return true;
            }

        private:
            std::array<uint8_t, RFSPACE_MAX_ITEM_SIZE> m_bytes;
            size_t m_size = 0;
            size_t m_expected = 2;
            size_t m_messageSize = 0;
            uint8_t m_type = 0;
            Clock::time_point m_deadline;
        };

        DeviceID identify(net::Socket& socket, const std::atomic<bool>& cancelled) {
            sendControl(socket, RFSPACE_CTRL_ITEM_PROD_ID, RFSPACE_MSG_TYPE_H2T_REQ_CTRL_ITEM);
            ControlReader reader;
            const auto deadline = Clock::now() + std::chrono::milliseconds(RFSPACE_TIMEOUT_MS);
            while (!cancelled && Clock::now() < deadline) {
                DeviceID id{};
                if (reader.read(socket, kPollMs) && reader.productId(id)) { return id; }
            }
            if (cancelled) { return {}; }
            throw std::runtime_error("RFSpace did not identify the receiver");
        }
    }

    Client::Client(std::shared_ptr<net::Socket> tcp, std::shared_ptr<net::Socket> udp, Stream& output,
                   const std::atomic<bool>& cancelled, DeviceID deviceId)
        : m_tcp(std::move(tcp)), m_udp(std::move(udp)), m_output(output), m_cancelled(cancelled),
          m_deviceId(deviceId), m_blockSize(dsp::sourceBlockSize(1228800, output)) {}

    Client::~Client() {
        {
            std::lock_guard lock(m_mutex);
            m_closing = true;
            m_output.stopWriter();
        }
        if (m_iqWorker.joinable()) { m_iqWorker.join(); }
        if (m_controlWorker.joinable()) { m_controlWorker.join(); }
    }

    std::vector<uint32_t> Client::getSamplerates() const {
        std::vector<uint32_t> rates;
        const auto fastest = m_deviceId == RFSPACE_DEV_ID_CLOUD_SDR || m_deviceId == RFSPACE_DEV_ID_CLOUD_IQ
            ? 122880000 / (4 * 25) : 80000000 / (4 * 25);
        for (int rate = fastest; rate >= 32000; rate /= 2) { rates.push_back(rate); }
        return rates;
    }

    void Client::enqueue(ControlItem item, uint64_t value) {
        std::lock_guard lock(m_mutex);
        enqueueLocked({item, value});
    }

    void Client::enqueueLocked(Command command) {
        if (closing()) { return; }
        if (command.item != RFSPACE_CTRL_ITEM_STATE && !m_commands.empty()
            && m_commands.back().item == command.item) {
            m_commands.back() = command;
        }
        else if (m_commands.size() < kMaxPendingCommands) {
            m_commands.push_back(command);
        }
        else {
            fail("RFSpace control queue is full");
        }
    }

    void Client::setFrequency(double freq) {
        constexpr double maxFrequency = (uint64_t{1} << 40) - 1;
        enqueue(RFSPACE_CTRL_ITEM_NCO_FREQUENCY,
                std::isfinite(freq) ? uint64_t(std::clamp(freq, 0.0, maxFrequency)) : 0);
    }

    void Client::setPort(RFPort port) {
        enqueue(RFSPACE_CTRL_ITEM_RF_PORT, port);
    }

    void Client::setGain(int8_t gain) {
        enqueue(RFSPACE_CTRL_ITEM_RF_GAIN, static_cast<uint8_t>(gain));
    }

    void Client::setSampleRate(uint32_t rate) {
        enqueue(RFSPACE_CTRL_ITEM_IQ_SAMP_RATE, rate);
    }

    uint64_t Client::start() {
        std::lock_guard lock(m_mutex);
        if (m_requestedRun == 0) {
            m_requestedRun = ++m_nextRun;
            enqueueLocked({RFSPACE_CTRL_ITEM_STATE, kRunComplex16, m_requestedRun});
        }
        return m_requestedRun;
    }

    void Client::stop() {
        std::lock_guard lock(m_mutex);
        if (m_requestedRun == 0) { return; }
        m_requestedRun = m_activeRun = 0;
        m_output.stopWriter();
        enqueueLocked({RFSPACE_CTRL_ITEM_STATE, kIdle});
    }

    bool Client::closing() const {
        return m_cancelled || m_closing || m_error.load() != nullptr;
    }

    void Client::fail(const char* reason) {
        const char* expected = nullptr;
        m_error.compare_exchange_strong(expected, reason);
    }

    void Client::runControl() {
        bool running = false;
        try {
            ControlReader reader;
            auto nextHeartbeat = Clock::now() + std::chrono::milliseconds(RFSPACE_HEARTBEAT_INTERVAL_MS);
            while (!closing()) {
                Command command{};
                bool haveCommand;
                {
                    std::lock_guard lock(m_mutex);
                    haveCommand = !m_commands.empty();
                    if (haveCommand) {
                        command = m_commands.front();
                        m_commands.pop_front();
                    }
                }
                if (haveCommand) {
                    sendSetting(*m_tcp, command.item, command.value);
                    if (command.item == RFSPACE_CTRL_ITEM_STATE) {
                        running = command.run != 0;
                        std::lock_guard lock(m_mutex);
                        if (command.run == m_requestedRun) { m_activeRun = command.run; }
                    }
                    else if (command.item == RFSPACE_CTRL_ITEM_IQ_SAMP_RATE) {
                        m_blockSize = dsp::sourceBlockSize(double(command.value), m_output);
                    }
                }
                if (Clock::now() >= nextHeartbeat) {
                    sendControl(*m_tcp, RFSPACE_CTRL_ITEM_STATE, RFSPACE_MSG_TYPE_H2T_REQ_CTRL_ITEM);
                    nextHeartbeat = Clock::now() + std::chrono::milliseconds(RFSPACE_HEARTBEAT_INTERVAL_MS);
                }
                reader.read(*m_tcp, haveCommand ? 0 : kPollMs);
            }
            if (running) { sendSetting(*m_tcp, RFSPACE_CTRL_ITEM_STATE, kIdle); }
        }
        catch (const std::exception& ex) {
            if (!closing()) {
                flog::warn("RFSpace control: {}", ex.what());
                fail(m_tcp->isOpen() ? "RFSpace control I/O failed" : "RFSpace control connection closed");
            }
        }
        m_tcp->close();
    }

    uint64_t Client::receiveRun(uint64_t previous) {
        std::lock_guard lock(m_mutex);
        if (closing()) { return 0; }
        if (m_activeRun != 0 && m_activeRun != previous) { m_output.clearWriteStop(); }
        return m_activeRun;
    }

    void Client::runIq() {
        std::array<int16_t, RFSPACE_UDP_RECV_SIZE / sizeof(int16_t)> buffer;
        auto* bytes = reinterpret_cast<uint8_t*>(buffer.data());
        uint64_t run = 0;
        int buffered = 0;
        int blockSize = 0;
        bool captureStarted = false;
        Clock::time_point firstPacket;
        while (!closing()) {
            const int size = m_udp->recv(bytes, RFSPACE_UDP_RECV_SIZE, false, kPollMs);
            if (size < 0 || !m_udp->isOpen()) { fail("Could not receive RFSpace UDP samples"); break; }
            if (size < 4 || size > RFSPACE_MAX_ITEM_SIZE) { continue; }
            const auto header = readLE(bytes, 2);
            if ((header >> 13) != RFSPACE_MSG_TYPE_T2H_DATA_ITEM_0) { continue; }
            const int declaredSize = header & 0x1FFF;
            if (size != (declaredSize == 0 ? RFSPACE_MAX_ITEM_SIZE : declaredSize)) { continue; }

            const auto active = receiveRun(run);
            if (run != active) {
                buffered = 0;
                blockSize = m_blockSize;
                run = active;
                captureStarted = false;
                firstPacket = Clock::now();
            }
            if (run == 0) { continue; }
            if (!captureStarted) {
                if (readLE(bytes + 2, 2) != 0 && Clock::now() - firstPacket < kCaptureStartWait) { continue; }
                captureStarted = true;
            }

            const int samples = (size - 4) / 4;
            for (int offset = 0; offset < samples;) {
                const int count = std::min(samples - offset, blockSize - buffered);
                volk_16i_s32f_convert_32f(reinterpret_cast<float*>(&m_output.writeBuf[buffered]),
                                        buffer.data() + 2 + 2 * offset, 32768.0f, 2 * count);
                buffered += count;
                offset += count;
                if (buffered == blockSize) {
                    buffered = 0;
                    if (!m_output.swap(blockSize)) { break; }
                    m_receivedIqRun = run;
                }
            }
        }
        m_udp->close();
    }

    std::unique_ptr<Client::Session> Client::openSession(std::string host, uint16_t port, std::shared_ptr<Stream> output) {
        return Session::open([host = std::move(host), port, output = std::move(output)]
                             (const std::atomic<bool>& cancelled) -> std::unique_ptr<Client> {
            auto tcp = net::connect(host, port, 5000);
            if (cancelled) { return nullptr; }
            // Bind the RFSpace UDP port and prime the NAT mapping before
            // requesting product information, as receivers expect.
            auto udp = net::openudp(tcp->peerAddress(), net::Address(net::IP_t{0}, port));
            const uint8_t dummy = 0x5A;
            if (udp->send(&dummy, 1) != 1) { throw std::runtime_error("Could not prime the RFSpace UDP socket"); }
            const auto id = identify(*tcp, cancelled);
            if (cancelled) { return nullptr; }
            sendSetting(*tcp, RFSPACE_CTRL_ITEM_STATE, kIdle);

            auto client = std::unique_ptr<Client>(new Client(std::move(tcp), std::move(udp), *output, cancelled, id));
            client->m_controlWorker = std::thread(&Client::runControl, client.get());
            client->m_iqWorker = std::thread(&Client::runIq, client.get());
            return client;
        });
    }
}
