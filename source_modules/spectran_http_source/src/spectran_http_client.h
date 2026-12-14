#pragma once

#include <dsp/stream.h>
#include <dsp/types.h>
#include <utils/source_session.h>

#include <cstdint>
#include <optional>

class SpectranHTTPClient {
public:
    using Stream = dsp::stream<dsp::complex_t>;
    using Session = SourceSession<SpectranHTTPClient>;

    struct Metadata {
        uint64_t centerFrequency;
        uint64_t sampleRate;
        uint64_t revision;
    };

    static std::unique_ptr<Session> openSession(std::string host, uint16_t port, std::shared_ptr<Stream> output);

    ~SpectranHTTPClient();
    uint64_t start(std::optional<uint64_t> frequency = std::nullopt);
    void stop();
    bool receivedIq(uint64_t run) const { return run != 0 && m_receivedIqRun == run; }

    std::optional<Metadata> metadataAfter(uint64_t revision);
    void acknowledgeMetadata(uint64_t revision);
    std::optional<std::string> streamError();

    void setCenterFrequency(uint64_t frequency);
    std::optional<std::string> takeTuneError();

private:
    class Connection;

    SpectranHTTPClient(std::string host, uint16_t port, Stream& output, const std::atomic<bool>& cancelled);
    bool closing() const;
    void runReceiver();
    void readStream();
    uint64_t publishMetadata(uint64_t frequency, uint64_t sampleRate);
    bool mayPublish(uint64_t run, uint64_t revision, uint64_t frequency);

    void queueTuneLocked(uint64_t frequency);
    void runTuner();
    void requestFrequency(uint64_t frequency, uint64_t sampleRate);

    const std::string m_host;
    const uint16_t m_port;
    Stream& m_output;
    const std::atomic<bool>& m_cancelled;
    std::atomic<bool> m_closing{false};
    std::atomic<uint64_t> m_receivedIqRun{0};
    std::unique_ptr<Connection> m_connection;

    // Short transfers of state only. Socket I/O, DSP reconfiguration, and
    // stream swaps all run outside this lock.
    std::mutex m_mutex;
    std::condition_variable m_changed;
    std::optional<Metadata> m_metadata;
    uint64_t m_appliedRevision = 0;
    uint64_t m_nextRun = 0;
    uint64_t m_activeRun = 0;
    uint64_t m_writerRun = 0;
    std::optional<uint64_t> m_startupFrequency;
    std::optional<std::string> m_streamError;
    std::optional<uint64_t> m_pendingTune;
    std::optional<uint64_t> m_tuning;
    std::optional<uint64_t> m_acceptedTune;
    std::optional<std::string> m_tuneError;
    std::thread m_receiver;
    std::thread m_tuner;
};
