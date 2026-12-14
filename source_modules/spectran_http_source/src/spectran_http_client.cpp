#include "spectran_http_client.h"

#include <utils/proto/http.h>

#include <algorithm>
#include <array>
#include <charconv>
#include <chrono>
#include <cstring>

namespace {
    using Clock = std::chrono::steady_clock;
    using namespace std::chrono_literals;
    constexpr int kPollMs = 25;
    constexpr auto kReadTimeout = 5s;

    // The metadata is a flat JSON line. Read the integral part as the
    // original client did for frequencies written with a decimal fraction.
    bool parseIntField(const std::string& json, std::string_view key, int64_t& value) {
        const auto found = json.find(key);
        if (found == std::string::npos) { return false; }
        auto offset = json.find_first_not_of(" \t", found + key.size());
        if (offset == std::string::npos || json[offset] != ':') { return false; }
        offset = json.find_first_not_of(" \t", offset + 1);
        if (offset == std::string::npos) { return false; }
        return std::from_chars(json.data() + offset, json.data() + json.size(), value).ec == std::errc();
    }

    std::pair<uint64_t, uint64_t> decodeMetadata(const std::string& json) {
        int64_t start = 0;
        int64_t end = 0;
        if (!parseIntField(json, "\"startFrequency\"", start) || !parseIntField(json, "\"endFrequency\"", end)) {
            throw std::runtime_error("Malformed Spectran metadata");
        }
        if (start < 0 || end > 1'000'000'000'000 || end < start) {
            throw std::runtime_error("Invalid frequency range in Spectran metadata");
        }

        int64_t rate = 0;
        if (!parseIntField(json, "\"sampleFrequency\"", rate)) { rate = end - start; }
        if (rate <= 0 || rate > 1'000'000'000) {
            throw std::runtime_error("Invalid sample rate in Spectran metadata");
        }
        const auto center = start + (end - start + 1) / 2;
        return {uint64_t(center), uint64_t(rate)};
    }
}

// Retains bytes read ahead from the HTTP header or chunk framing. All
// blocking reads use short polls and a deadline for the complete operation.
class SpectranHTTPClient::Connection {
public:
    Connection(std::shared_ptr<net::Socket> socket, const SpectranHTTPClient& client)
        : m_socket(std::move(socket)), m_client(client) {}

    void send(net::http::RequestHeader& request, const std::string& body = {}) {
        const auto data = request.serialize() + body;
        const auto deadline = Clock::now() + kReadTimeout;
        for (size_t offset = 0; offset < data.size();) {
            check(deadline);
            const int sent = m_socket->send(reinterpret_cast<const uint8_t*>(data.data() + offset), data.size() - offset);
            if (sent > 0) { offset += sent; }
            else { std::this_thread::sleep_for(2ms); }
        }
    }

    int responseStatus() {
        constexpr size_t maxHeader = 64 * 1024;
        const auto deadline = Clock::now() + kReadTimeout;
        std::string header;
        for (;;) {
            const auto line = readLine(8192, deadline);
            if (line.empty() || line == "\r") { break; }
            header += line + '\n';
            if (header.size() > maxHeader) { throw std::runtime_error("Spectran HTTP response header too large"); }
        }
        net::http::ResponseHeader response;
        response.deserialize(header);
        return response.getStatusCode();
    }

    std::string readLine(size_t cap, Clock::time_point deadline = Clock::now() + kReadTimeout) {
        std::string line;
        for (;;) {
            if (m_cursor == m_end) {
                m_end = receive(m_buffer.data(), m_buffer.size(), deadline);
                m_cursor = 0;
            }
            const uint8_t* start = m_buffer.data() + m_cursor;
            const auto* newline = static_cast<const uint8_t*>(std::memchr(start, '\n', m_end - m_cursor));
            const size_t size = newline ? size_t(newline - start) : m_end - m_cursor;
            if (line.size() + size > cap) { throw std::runtime_error("Spectran HTTP line too large"); }
            line.append(reinterpret_cast<const char*>(start), size);
            m_cursor += size;
            if (newline) {
                ++m_cursor;
                return line;
            }
        }
    }

    void readBytes(void* destination, size_t size) {
        auto* out = static_cast<uint8_t*>(destination);
        const auto deadline = Clock::now() + kReadTimeout;
        const size_t buffered = std::min(size, m_end - m_cursor);
        std::memcpy(out, m_buffer.data() + m_cursor, buffered);
        m_cursor += buffered;
        for (size_t offset = buffered; offset < size;) {
            offset += receive(out + offset, size - offset, deadline);
        }
    }

    void close() { m_socket->close(); }

private:
    void check(Clock::time_point deadline) const {
        if (m_client.closing()) { throw std::runtime_error("Spectran session cancelled"); }
        if (!m_socket->isOpen()) { throw std::runtime_error("Spectran HTTP connection closed"); }
        if (Clock::now() >= deadline) { throw std::runtime_error("Spectran HTTP request or data timed out"); }
    }

    size_t receive(uint8_t* data, size_t size, Clock::time_point deadline) {
        for (;;) {
            check(deadline);
            const auto received = m_socket->recv(data, size, false, kPollMs);
            if (received > 0) { return size_t(received); }
            if (received < 0 && m_socket->isOpen()) { throw std::runtime_error("Could not read Spectran HTTP data"); }
        }
    }

    const std::shared_ptr<net::Socket> m_socket;
    const SpectranHTTPClient& m_client;
    std::array<uint8_t, 8192> m_buffer;
    size_t m_cursor = 0;
    size_t m_end = 0;
};

SpectranHTTPClient::SpectranHTTPClient(std::string host, uint16_t port, Stream& output,
                                       const std::atomic<bool>& cancelled)
    : m_host(std::move(host)), m_port(port), m_output(output), m_cancelled(cancelled) {}

SpectranHTTPClient::~SpectranHTTPClient() {
    {
        std::lock_guard lock(m_mutex);
        m_closing = true;
        m_output.stopWriter();
    }
    m_changed.notify_all();
    if (m_receiver.joinable()) { m_receiver.join(); }
    if (m_tuner.joinable()) { m_tuner.join(); }
}

std::unique_ptr<SpectranHTTPClient::Session> SpectranHTTPClient::openSession(std::string host, uint16_t port,
                                                                           std::shared_ptr<Stream> output) {
    return Session::open([host = std::move(host), port, output = std::move(output)]
                         (const std::atomic<bool>& cancelled) -> std::unique_ptr<SpectranHTTPClient> {
        auto socket = net::connect(host, port, 5000);
        if (cancelled) { return nullptr; }
        auto client = std::unique_ptr<SpectranHTTPClient>(new SpectranHTTPClient(host, port, *output, cancelled));
        client->m_connection = std::make_unique<Connection>(std::move(socket), *client);
        net::http::RequestHeader request(net::http::METHOD_GET, "/stream?format=float32", host);
        client->m_connection->send(request);
        const int status = client->m_connection->responseStatus();
        if (status != net::http::STATUS_CODE_OK) {
            throw std::runtime_error("Spectran stream returned HTTP " + std::to_string(status));
        }
        if (cancelled) { return nullptr; }
        client->m_receiver = std::thread(&SpectranHTTPClient::runReceiver, client.get());
        client->m_tuner = std::thread(&SpectranHTTPClient::runTuner, client.get());
        return client;
    });
}

bool SpectranHTTPClient::closing() const {
    return m_cancelled || m_closing;
}

uint64_t SpectranHTTPClient::start(std::optional<uint64_t> frequency) {
    std::lock_guard lock(m_mutex);
    if (m_activeRun == 0) {
        m_activeRun = ++m_nextRun;
        m_startupFrequency = frequency;
        if (frequency) {
            queueTuneLocked(*frequency);
            m_changed.notify_all();
        }
    }
    return m_activeRun;
}

void SpectranHTTPClient::stop() {
    {
        std::lock_guard lock(m_mutex);
        m_activeRun = 0;
        m_output.stopWriter();
    }
    m_changed.notify_all();
}

std::optional<SpectranHTTPClient::Metadata> SpectranHTTPClient::metadataAfter(uint64_t revision) {
    std::lock_guard lock(m_mutex);
    if (m_metadata && m_metadata->revision > revision) { return m_metadata; }
    return std::nullopt;
}

void SpectranHTTPClient::acknowledgeMetadata(uint64_t revision) {
    {
        std::lock_guard lock(m_mutex);
        m_appliedRevision = std::max(m_appliedRevision, revision);
    }
    m_changed.notify_all();
}

std::optional<std::string> SpectranHTTPClient::streamError() {
    std::lock_guard lock(m_mutex);
    return m_streamError;
}

uint64_t SpectranHTTPClient::publishMetadata(uint64_t frequency, uint64_t sampleRate) {
    std::lock_guard lock(m_mutex);
    if (!m_metadata || m_metadata->centerFrequency != frequency || m_metadata->sampleRate != sampleRate) {
        const uint64_t revision = m_metadata ? m_metadata->revision + 1 : 1;
        m_metadata = Metadata{frequency, sampleRate, revision};
        m_changed.notify_all();
    }
    if (m_acceptedTune == frequency) { m_acceptedTune.reset(); }
    return m_metadata->revision;
}

bool SpectranHTTPClient::mayPublish(uint64_t run, uint64_t revision, uint64_t frequency) {
    std::unique_lock lock(m_mutex);
    const auto waitingForTune = [&] { return m_receivedIqRun != run && m_startupFrequency.has_value(); };
    const auto discard = [&] {
        // Check the center of this chunk, since the latest metadata or a
        // successful PUT alone cannot confirm the frequency of these samples.
        return closing() || m_activeRun != run || (waitingForTune() && frequency != *m_startupFrequency);
    };
    m_changed.wait(lock, [&] {
        // Drain old-center chunks while the control request is in flight.
        // A matching chunk can wait for the control reply and DSP acknowledgement.
        const bool tunePending = waitingForTune() && (m_pendingTune || m_tuning);
        return discard() || (!tunePending && m_appliedRevision >= revision);
    });
    if (discard()) { return false; }
    if (m_writerRun != run) {
        m_output.clearWriteStop();
        m_writerRun = run;
    }
    return true;
}

void SpectranHTTPClient::runReceiver() {
    try {
        readStream();
    }
    catch (const std::exception& e) {
        std::lock_guard lock(m_mutex);
        if (!closing() && !m_streamError) { m_streamError = e.what(); }
    }
    m_connection->close();
}

void SpectranHTTPClient::readStream() {
    while (!closing()) {
        net::http::ChunkHeader chunk;
        chunk.deserialize(m_connection->readLine(4096));
        const size_t length = chunk.getLength();
        if (length == 0) { throw std::runtime_error("Spectran HTTP stream ended"); }

        const std::string line = m_connection->readLine(std::min<size_t>(length, 64 * 1024));
        if (length < line.size() + 2) { throw std::runtime_error("Spectran chunk shorter than its metadata"); }
        uint8_t separator;
        m_connection->readBytes(&separator, 1);
        if (separator != 0x1E) { throw std::runtime_error("Missing Spectran record separator"); }

        const auto [frequency, sampleRate] = decodeMetadata(line);
        const auto revision = publishMetadata(frequency, sampleRate);
        uint64_t run;
        {
            std::lock_guard lock(m_mutex);
            run = m_activeRun;
        }

        const size_t capacity = size_t(m_output.capacity()) * sizeof(dsp::complex_t);
        size_t remaining = length - line.size() - 2;
        while (remaining > 0 && !closing()) {
            const size_t size = std::min(remaining, capacity);
            m_connection->readBytes(m_output.writeBuf, size);
            remaining -= size;

            const int samples = int(size / sizeof(dsp::complex_t));
            if (run && samples > 0 && mayPublish(run, revision, frequency) && m_output.swap(samples)) {
                m_receivedIqRun = run;
            }
        }

        char trailer[2];
        m_connection->readBytes(trailer, sizeof(trailer));
        if (trailer[0] != '\r' || trailer[1] != '\n') { throw std::runtime_error("Missing Spectran chunk CRLF"); }
    }
}

void SpectranHTTPClient::setCenterFrequency(uint64_t frequency) {
    {
        std::lock_guard lock(m_mutex);
        if (m_activeRun && m_receivedIqRun != m_activeRun) { m_startupFrequency = frequency; }
        queueTuneLocked(frequency);
    }
    m_changed.notify_all();
}

void SpectranHTTPClient::queueTuneLocked(uint64_t frequency) {
    if (m_pendingTune == frequency || (!m_pendingTune && m_tuning == frequency)) { return; }
    m_tuneError.reset();
    if (!m_tuning && !m_acceptedTune && m_metadata && m_metadata->centerFrequency == frequency) {
        m_pendingTune.reset();
        return;
    }
    m_pendingTune = frequency;
}

std::optional<std::string> SpectranHTTPClient::takeTuneError() {
    std::lock_guard lock(m_mutex);
    return std::exchange(m_tuneError, std::nullopt);
}

void SpectranHTTPClient::runTuner() {
    for (;;) {
        uint64_t frequency;
        uint64_t sampleRate;
        {
            std::unique_lock lock(m_mutex);
            m_changed.wait(lock, [this] { return closing() || (m_metadata && m_pendingTune); });
            if (closing()) { return; }
            frequency = *m_pendingTune;
            sampleRate = m_metadata->sampleRate;
            m_pendingTune.reset();
            m_tuning = frequency;
        }
        std::optional<std::string> error;
        try {
            requestFrequency(frequency, sampleRate);
        }
        catch (const std::exception& e) {
            error = e.what();
        }
        {
            std::lock_guard lock(m_mutex);
            m_tuning.reset();
            if (closing()) { return; }
            if (!error) {
                m_acceptedTune = m_metadata->centerFrequency == frequency ? std::nullopt : std::optional<uint64_t>(frequency);
            }
            if (!m_pendingTune) {
                if (error && m_activeRun && m_receivedIqRun != m_activeRun && m_startupFrequency) {
                    m_streamError = std::move(error);
                    m_activeRun = 0;
                }
                else { m_tuneError = std::move(error); }
            }
        }
        m_changed.notify_all();
    }
}

void SpectranHTTPClient::requestFrequency(uint64_t frequency, uint64_t sampleRate) {
    Connection control(net::connect(m_host, m_port, 5000), *this);
    net::http::RequestHeader request(net::http::METHOD_PUT, "/remoteconfig", m_host);
    const auto rate = std::to_string(sampleRate);
    const std::string body = "{\"receiverName\":\"Block_IQDemodulator_0\",\"simpleconfig\":{\"main\":{\"centerfreq\":"
        + std::to_string(frequency) + ",\"samplerate\":" + rate + ",\"spanfreq\":" + rate + "}}}";
    request.setField("Content-Length", std::to_string(body.size()));
    request.setField("Content-Type", "application/json");
    control.send(request, body);
    const int status = control.responseStatus();
    if (status < 200 || status >= 300) { throw std::runtime_error("Spectran tune returned HTTP " + std::to_string(status)); }
}
