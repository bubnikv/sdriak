#include "rtl_tcp_client.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <limits>
#include <vector>

namespace rtltcp {
    namespace {
        using Clock = std::chrono::steady_clock;
        using namespace std::chrono_literals;
        constexpr int kReadPollMs = 25;
        constexpr auto kGreetingTimeout = 3s;

        uint32_t frequencyWord(double frequency) {
            if (!std::isfinite(frequency)) { return 0; }
            return static_cast<uint32_t>(std::clamp(frequency, 0.0, double(std::numeric_limits<uint32_t>::max())));
        }

        void readGreeting(net::Socket& socket, const std::atomic<bool>& cancelled, GreetingStatus* status) {
            // rtl_tcp sends the RTL0 magic, tuner type, and tuner gain count.
            // Consume all twelve bytes before treating the stream as IQ.
            std::array<uint8_t, 12> greeting;
            const auto deadline = Clock::now() + kGreetingTimeout;
            size_t offset = 0;
            while (offset < greeting.size() && !cancelled) {
                if (Clock::now() >= deadline) {
                    if (offset >= 4) { throw std::runtime_error("Incomplete RTL0 greeting from RTL-TCP"); }
                    if (status) { status->retryRawIq = true; }
                    throw std::runtime_error("RTL-TCP greeting timed out");
                }
                const int count = socket.recv(greeting.data() + offset, greeting.size() - offset, false, kReadPollMs);
                if (count < 0) { throw std::runtime_error("Could not read the RTL-TCP greeting"); }
                if (!socket.isOpen()) {
                    if (offset >= 4) { throw std::runtime_error("RTL-TCP closed before completing its RTL0 greeting"); }
                    if (status) { status->retryRawIq = true; }
                    throw std::runtime_error("RTL-TCP closed before sending its greeting");
                }
                if (count == 0) { continue; }
                offset += count;
                if (offset >= 4 && std::memcmp(greeting.data(), "RTL0", 4) != 0) {
                    if (status) { status->retryRawIq = true; }
                    throw std::runtime_error("Expected an RTL0 greeting from RTL-TCP");
                }
            }
        }
    }

    Client::Client(std::shared_ptr<net::Socket> socket, Stream& output, const std::atomic<bool>& cancelled,
                   std::function<void()> firstIq)
        : m_socket(std::move(socket)), m_output(output), m_cancelled(cancelled), m_firstIq(std::move(firstIq)),
          m_worker(&Client::run, this) {}

    Client::~Client() {
        {
            std::lock_guard lock(m_mutex);
            m_closing = true;
        }
        m_startReady.notify_one();
        m_output.stopWriter();
        m_worker.join();
    }

    void Client::start(Settings settings) {
        {
            std::lock_guard lock(m_mutex);
            m_settings = settings;
        }
        m_startReady.notify_one();
    }

    void Client::set(Setting setting, uint32_t value) {
        std::lock_guard lock(m_mutex);
        if (stopped()) { return; }
        if (!m_commands.empty() && m_commands.back().setting == setting) {
            m_commands.back().value = value;
        }
        else if (m_commands.size() < 128) {
            m_commands.push_back({setting, value});
        }
        else {
            fail("RTL-TCP command queue is full");
        }
    }

    void Client::setFrequency(double frequency) {
        set(Setting::Frequency, frequencyWord(frequency));
    }

    bool Client::stopped() const {
        return m_cancelled || m_closing || m_error.load() != nullptr;
    }

    void Client::fail(const char* reason) {
        const char* expected = nullptr;
        m_error.compare_exchange_strong(expected, reason);
    }

    bool Client::send(Command command) {
        std::array<uint8_t, 5> bytes{static_cast<uint8_t>(command.setting)};
        const uint32_t networkValue = htonl(command.value);
        std::memcpy(bytes.data() + 1, &networkValue, sizeof(networkValue));
        const auto deadline = Clock::now() + std::chrono::milliseconds(500);
        size_t offset = 0;
        while (offset < bytes.size() && !stopped()) {
            const int count = m_socket->send(bytes.data() + offset, bytes.size() - offset);
            if (count > 0) {
                offset += count;
            }
            else if (!m_socket->isOpen() || Clock::now() >= deadline) {
                fail("Could not send an RTL-TCP command");
                return false;
            }
            else {
                std::this_thread::sleep_for(std::chrono::milliseconds(2));
            }
        }
        return offset == bytes.size();
    }

    void Client::run() {
        try {
            Settings settings;
            {
                std::unique_lock lock(m_mutex);
                m_startReady.wait(lock, [this] { return m_settings.has_value() || stopped(); });
                if (stopped()) { return; }
                settings = *m_settings;
            }
            streamIq(settings);
        }
        catch (...) {
            fail("Could not process RTL-TCP samples");
        }
    }

    void Client::streamIq(const Settings& settings) {
        const Command initial[] = {
            {Setting::Frequency, frequencyWord(settings.frequency)},
            {Setting::SampleRate, settings.sampleRate},
            {Setting::Ppm, static_cast<uint32_t>(settings.ppm)},
            {Setting::DirectSampling, static_cast<uint32_t>(settings.directSampling)},
            {Setting::RtlAgc, settings.rtlAgc},
            {Setting::BiasTee, settings.biasTee},
            {Setting::OffsetTuning, settings.offsetTuning},
            {Setting::GainMode, !settings.tunerAgc},
        };
        for (const auto& command : initial) {
            if (!send(command)) { return; }
        }
        if (!settings.tunerAgc && !send({Setting::GainIndex, static_cast<uint32_t>(settings.gainIndex)})) { return; }

        const int blockSize = dsp::sourceBlockSize(settings.sampleRate, m_output);
        std::vector<uint8_t> buffer(size_t(blockSize) * 2);
        size_t buffered = 0;
        m_output.clearWriteStop();
        if (stopped()) {
            m_output.stopWriter();
            return;
        }

        while (!stopped()) {
            // Keep receiving under a burst of UI changes. A partial command
            // write stays ahead of all later commands.
            for (int i = 0; i < 16 && !stopped(); ++i) {
                Command command;
                {
                    std::lock_guard lock(m_mutex);
                    if (m_commands.empty()) { break; }
                    command = m_commands.front();
                    m_commands.pop_front();
                }
                if (!send(command)) { return; }
            }
            if (stopped()) { return; }

            const int count = m_socket->recv(buffer.data() + buffered, buffer.size() - buffered, false, kReadPollMs);
            if (!m_socket->isOpen()) {
                if (!stopped()) { fail("RTL-TCP closed the connection"); }
                return;
            }
            if (count < 0) {
                if (!stopped()) { fail("Could not receive RTL-TCP samples"); }
                return;
            }
            if (count > 0) { buffered += count; }
            if (buffered < 2 || (count > 0 && buffered < buffer.size())) { continue; }

            const int samples = int(buffered / 2);
            for (int i = 0; i < samples; ++i) {
                m_output.writeBuf[i].re = (float(buffer[i * 2]) - 128.0f) / 128.0f;
                m_output.writeBuf[i].im = (float(buffer[i * 2 + 1]) - 128.0f) / 128.0f;
            }
            if (stopped() || !m_output.swap(samples)) { return; }
            if (!m_receivedIq.exchange(true) && m_firstIq) { m_firstIq(); }

            // An odd byte at a packet boundary is the I of the next sample.
            if (buffered % 2) { buffer[0] = buffer[buffered - 1]; }
            buffered %= 2;
        }
    }

    std::unique_ptr<Session> openSession(std::string host, uint16_t port, std::shared_ptr<Client::Stream> output,
                                         std::function<void()> firstIq, bool rawIq,
                                         std::shared_ptr<GreetingStatus> greetingStatus) {
        return Session::open([host = std::move(host), port, output = std::move(output),
                              firstIq = std::move(firstIq), rawIq,
                              greetingStatus = std::move(greetingStatus)](const std::atomic<bool>& cancelled) -> std::unique_ptr<Client> {
            auto socket = net::connect(host, port, 5000);
            if (cancelled) { return nullptr; }
            if (!rawIq) { readGreeting(*socket, cancelled, greetingStatus.get()); }
            if (cancelled) { return nullptr; }
            return std::make_unique<Client>(std::move(socket), *output, cancelled, firstIq);
        });
    }
}
