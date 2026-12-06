#include "spectran_session.h"

#include <utils/session_worker.h>

#include <algorithm>
#include <cstring>
#include <limits>
#include <stdexcept>
#include <utility>

namespace spectran {
    using Clock = std::chrono::steady_clock;
    using namespace std::chrono_literals;

    bool Settings::operator==(const Settings& other) const {
        return frequency == other.frequency && compression == other.compression && gainMode == other.gainMode
            && refLevel == other.refLevel && amp == other.amp && preamp == other.preamp;
    }

    Session::Session(std::shared_ptr<Stream> output, OpenBackend factory, std::chrono::milliseconds firstIqTimeout)
        : m_output(std::move(output)), m_factory(std::move(factory)), m_firstIqTimeout(firstIqTimeout) {}

    namespace {
        // RTSA initialization and shutdown are process-wide. Keep even
        // retired module instances on the same serial worker.
        SessionWorker& sessionWorker() {
            static auto* const worker = new SessionWorker;
            return *worker;
        }
    }

    std::shared_ptr<Session> Session::open(std::shared_ptr<Stream> output, OpenBackend factory, std::chrono::milliseconds firstIqTimeout) {
        auto session = std::shared_ptr<Session>(new Session(std::move(output), std::move(factory), firstIqTimeout));
        sessionWorker().submit([session] { session->run(); });
        return session;
    }

    void Session::waitForShutdown() { sessionWorker().waitIdle(); }

    uint64_t Session::discover(std::string preferred, bool rescan) {
        uint64_t generation;
        {
            std::lock_guard lock(m_mutex);
            generation = ++m_nextDiscovery;
            m_catalogue.reset();
            const bool needScan = rescan || (m_discovery && m_discovery->rescan);
            m_discovery = DiscoveryRequest{generation, std::move(preferred), needScan};
        }
        m_changed.notify_one();
        return generation;
    }

    std::optional<Session::Catalogue> Session::takeCatalogue() {
        std::lock_guard lock(m_mutex);
        return std::exchange(m_catalogue, std::nullopt);
    }

    uint64_t Session::play(std::wstring serial, Rate rate, Settings settings) {
        uint64_t generation;
        {
            std::lock_guard lock(m_mutex);
            generation = ++m_nextPlayback;
            m_activePlayback = generation;
            m_output->stopWriter();
            m_playback.reset();
            m_settings = settings;
            m_play = PlayRequest{generation, std::move(serial), rate, settings};
        }
        m_changed.notify_one();
        return generation;
    }

    void Session::update(Settings settings) {
        std::lock_guard lock(m_mutex);
        m_settings = settings;
    }

    std::optional<Session::Playback> Session::takePlayback() {
        std::lock_guard lock(m_mutex);
        return std::exchange(m_playback, std::nullopt);
    }

    void Session::stop() {
        {
            std::lock_guard lock(m_mutex);
            m_activePlayback = 0;
            m_play.reset();
            m_playback.reset();
            m_output->stopWriter();
        }
        m_changed.notify_one();
    }

    void Session::retire() {
        {
            std::lock_guard lock(m_mutex);
            m_retired = true;
            m_activePlayback = 0;
            m_output->stopWriter();
        }
        m_changed.notify_one();
    }

    Backend& Session::backend() {
        if (!m_backend) { m_backend = m_factory(); }
        if (!m_backend) { throw std::runtime_error("Could not open the Spectran backend"); }
        return *m_backend;
    }

    void Session::run() {
        for (;;) {
            std::optional<DiscoveryRequest> discovery;
            std::optional<PlayRequest> play;
            {
                std::unique_lock lock(m_mutex);
                m_changed.wait(lock, [this] { return m_retired || m_discovery || m_play; });
                if (m_retired) { break; }
                if (m_discovery) { discovery.swap(m_discovery); }
                else { play.swap(m_play); }
            }
            if (discovery) { discover(*discovery); }
            else { capture(*play); }
        }
        m_backend.reset();
    }

    void Session::discover(const DiscoveryRequest& request) {
        Catalogue result{request.generation, {}, std::nullopt, {}, {}};
        try {
            if (request.rescan || m_devices.empty()) {
                m_devices.clear();
                m_devices = backend().scan();
            }
            result.devices = m_devices;
            if (!m_devices.empty()) {
                auto selected = std::find_if(m_devices.begin(), m_devices.end(), [&](const auto& device) {
                    return device.label == request.preferred;
                });
                if (selected == m_devices.end()) { selected = m_devices.begin(); }
                result.selected = static_cast<size_t>(selected - m_devices.begin());
                {
                    std::lock_guard lock(m_mutex);
                    if (m_retired || request.generation != m_nextDiscovery) { return; }
                }
                result.rates = backend().rates(selected->serial);
                if (result.rates.empty()) { result.error = "The Spectran has no supported sample rates"; }
            }
        }
        catch (const std::exception& error) { result.error = error.what(); }
        std::lock_guard lock(m_mutex);
        if (!m_retired && request.generation == m_nextDiscovery) { m_catalogue = std::move(result); }
    }

    void Session::publish(Playback result) {
        std::lock_guard lock(m_mutex);
        if (result.generation == m_activePlayback) { m_playback = std::move(result); }
    }

    void Session::capture(const PlayRequest& request) {
        const auto cancelled = [this, generation = request.generation] { return m_activePlayback != generation; };
        try {
            {
                std::lock_guard lock(m_mutex);
                if (cancelled()) { return; }
                m_output->clearWriteStop();
            }
            auto& device = backend();
            struct StopCapture {
                Backend& device;
                ~StopCapture() { device.stop(); }
            } stop{device};
            if (cancelled()) { return; }
            auto applied = request.settings;
            Playback state{request.generation, false, device.start(request.serial, request.rate, applied, cancelled), {}};
            publish(state);
            const auto deadline = Clock::now() + m_firstIqTimeout;

            while (!cancelled()) {
                if (!state.streaming && Clock::now() >= deadline) {
                    throw std::runtime_error("Timed out waiting for the first Spectran IQ packet");
                }
                Settings desired;
                {
                    std::lock_guard lock(m_mutex);
                    desired = m_settings;
                }
                if (!(desired == applied)) {
                    state.reference = device.apply(desired);
                    applied = desired;
                    publish(state);
                }
                if (cancelled()) { break; }
                const auto packet = device.nextPacket();
                if (!packet) {
                    std::this_thread::sleep_for(1ms);
                    continue;
                }
                // Consume every SDK packet, even an empty packet or one
                // interrupted by Stop. Copy large packets in stream-sized chunks.
                if (packet->samples > std::numeric_limits<size_t>::max() / (2 * sizeof(float))) {
                    device.consumePacket();
                    throw std::runtime_error("Invalid Spectran IQ packet size");
                }
                const size_t capacity = m_output->capacity();
                for (size_t done = 0; packet->iq && done < packet->samples && !cancelled();) {
                    const auto count = std::min(packet->samples - done, capacity);
                    std::memcpy(m_output->writeBuf, packet->iq + done * 2, count * sizeof(dsp::complex_t));
                    if (!m_output->swap(static_cast<int>(count))) { break; }
                    if (!state.streaming) {
                        state.streaming = true;
                        publish(state);
                    }
                    done += count;
                }
                device.consumePacket();
            }
        }
        catch (const std::exception& error) { publish({request.generation, false, {}, error.what()}); }
    }
}
