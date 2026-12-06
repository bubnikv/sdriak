#include "sdriak_server_session.h"

#include <utils/session_worker.h>

#include <cmath>
#include <stdexcept>
#include <utility>

namespace server {
    namespace {
        using Clock = std::chrono::steady_clock;
        using namespace std::chrono_literals;
        // The server can still be connecting to its own upstream receiver
        // after START. Include its connection, admission, and first-IQ waits.
        constexpr auto kFirstIqTimeout = 25s;

        struct PendingAck {
            std::shared_ptr<PacketWaiter> waiter;
            Clock::time_point deadline;

            void set(std::shared_ptr<PacketWaiter> request) {
                if (!request) { throw std::runtime_error("Could not send a command to the SDRIAK server"); }
                waiter = std::move(request);
                deadline = Clock::now() + std::chrono::milliseconds(PROTOCOL_TIMEOUT_MS);
            }

            std::shared_ptr<PacketWaiter> take(Clock::time_point now, const char* timeout) {
                if (!waiter) { return nullptr; }
                if (waiter->await(0)) { return std::exchange(waiter, nullptr); }
                if (now >= deadline) { throw std::runtime_error(timeout); }
                return nullptr;
            }
        };
    }

    Session::Session(std::string host, uint16_t port, bool viaProxy, std::optional<AuthKey> auth, std::shared_ptr<Stream> output)
        : m_host(std::move(host)), m_port(port), m_viaProxy(viaProxy), m_auth(std::move(auth)), m_output(std::move(output)) {}

    Session::~Session() { clearAuth(); }

    std::shared_ptr<Session> Session::open(std::string host, uint16_t port, bool viaProxy,
                                           std::optional<AuthKey> auth, std::shared_ptr<Stream> output) {
        static auto* const worker = new SessionWorker;
        auto session = std::shared_ptr<Session>(new Session(std::move(host), port, viaProxy, std::move(auth), std::move(output)));
        worker->submit([session] { session->run(); });
        return session;
    }

    void Session::clearAuth() {
        if (m_auth) { std::fill(m_auth->begin(), m_auth->end(), 0); }
        m_auth.reset();
    }

    void Session::retire() {
        {
            std::lock_guard lock(m_mutex);
            m_client = nullptr;
            m_retired = true;
        }
        m_changed.notify_one();
    }

    uint64_t Session::play(double frequency) {
        uint64_t generation;
        {
            std::lock_guard lock(m_mutex);
            generation = m_playback.generation + 1;
            m_playback = {generation, frequency, true};
            ++m_revision;
        }
        m_changed.notify_one();
        return generation;
    }

    void Session::stop() {
        {
            std::lock_guard lock(m_mutex);
            if (!m_playback.requested) { return; }
            ++m_playback.generation;
            m_playback.requested = false;
            ++m_revision;
        }
        m_changed.notify_one();
    }

    void Session::tune(double frequency) {
        if (!std::isfinite(frequency)) { return; }
        {
            std::lock_guard lock(m_mutex);
            if (!m_playback.requested || m_playback.frequency == frequency) { return; }
            m_playback.frequency = frequency;
            ++m_revision;
        }
        m_changed.notify_one();
    }

    void Session::setOptions(Options options) {
        {
            std::lock_guard lock(m_mutex);
            m_options = options;
            ++m_revision;
        }
        m_changed.notify_one();
    }

    bool Session::queueMenuAction(Client::MenuAction action) {
        {
            std::lock_guard lock(m_mutex);
            constexpr size_t maxPending = 16;
            if (m_retired || (remoteMenuBusy() && !action.syncRequired) || m_menuActions.size() >= maxPending) { return false; }
            const bool sync = action.syncRequired;
            m_menuActions.push_back(std::move(action));
            if (sync) { ++m_syncMenuActions; }
            ++m_revision;
        }
        m_changed.notify_one();
        return true;
    }

    bool Session::isCurrentTune(const Playback& request) {
        std::lock_guard lock(m_mutex);
        return !m_retired && m_playback.requested && m_playback.generation == request.generation &&
               m_playback.frequency == request.frequency;
    }

    void Session::run() {
        if (m_retired) { return; }
        std::shared_ptr<Client> peer;
        try {
            peer = m_auth ? connect(m_host, m_port, m_output.get(), *m_auth, 3000, &m_retired, m_viaProxy)
                          : connect(m_host, m_port, m_output.get(), std::string{}, 3000, &m_retired, m_viaProxy);
            clearAuth();
            {
                std::lock_guard lock(m_mutex);
                if (!m_retired) { m_client = peer.get(); }
            }
            service(*peer);
        }
        catch (const std::exception& e) {
            clearAuth();
            if (!m_retired) {
                m_error = e.what();
                m_failed = true;
            }
        }
        if (peer) { peer->close(); }
        // Keep a published client alive until the owner has released it.
        std::unique_lock lock(m_mutex);
        m_changed.wait(lock, [this] { return m_retired.load(); });
    }

    void Session::service(Client& peer) {
        PendingAck frequencyAck{}, menuAck{};
        uint64_t activeRun = 0;
        uint64_t sentRun = 0;
        uint64_t menuEpoch = 0;
        uint64_t sentMenuEpoch = 0;
        double sentFrequency = 0.0;
        std::optional<double> acknowledged;
        bool streamStarted = false;
        bool refreshMenu = false;
        bool menuActionInFlight = false;
        uint64_t firstIqBaseline = 0;
        Clock::time_point firstIqDeadline{};
        Clock::time_point nextStats{};
        std::optional<Options> appliedOptions;

        while (!m_retired) {
            if (peer.serverBusy) { throw std::runtime_error("Server busy"); }
            if (!peer.isOpen()) {
                const auto* upstreamError = peer.upstreamError();
                throw std::runtime_error(upstreamError ? *upstreamError : "Disconnected from the SDRIAK server");
            }
            Playback request;
            std::optional<Options> options;
            uint64_t revision;
            {
                std::lock_guard lock(m_mutex);
                if (m_retired) { return; }
                request = m_playback;
                options = std::exchange(m_options, std::nullopt);
                revision = m_revision;
            }
            const auto now = Clock::now();

            if (activeRun != request.generation) {
                if (streamStarted) {
                    peer.stopStream();
                    refreshMenu = true;
                }
                activeRun = request.generation;
                streamStarted = false;
                acknowledged.reset();
            }

            if (options) {
                if (!appliedOptions || appliedOptions->sampleType != options->sampleType) { peer.setSampleType(options->sampleType); }
                if (!appliedOptions || appliedOptions->compression != options->compression) { peer.setCompression(options->compression); }
                if (!appliedOptions || appliedOptions->prebufferMs != options->prebufferMs) { peer.setRxPrebufferMsec(options->prebufferMs); }
                appliedOptions = options;
            }

            // Menu actions go out before playback commands. A queued action
            // may select another remote source, so it must reach the server
            // before the TUNE and START meant for whatever it selects.
            if (peer.takeMenuInvalidation()) { refreshMenu = true; }
            if (auto reply = menuAck.take(now, "Timed out refreshing the remote menu")) {
                if (!peer.applyMenu(reply->data())) { throw std::runtime_error("Invalid remote menu from the SDRIAK server"); }
                if (menuActionInFlight) { --m_syncMenuActions; }
                menuActionInFlight = false;
            }
            bool menuIdle = !menuAck.waiter;
            if (menuIdle) {
                std::optional<Client::MenuAction> action;
                bool queueEmpty;
                {
                    std::lock_guard lock(m_mutex);
                    if (!m_menuActions.empty()) {
                        action = std::move(m_menuActions.front());
                        m_menuActions.pop_front();
                    }
                    queueEmpty = m_menuActions.empty();
                }
                menuIdle = !action && queueEmpty;
                if (action) {
                    // Before START, a frequency acknowledged earlier may
                    // belong to a source this action replaces. Tune again.
                    if (!streamStarted) {
                        ++menuEpoch;
                        acknowledged.reset();
                    }
                    menuActionInFlight = action->syncRequired;
                    auto waiter = peer.sendMenuAction(std::move(*action));
                    if (menuActionInFlight) { menuAck.set(std::move(waiter)); }
                    menuIdle = queueEmpty && !menuActionInFlight;
                }
                else if (refreshMenu) {
                    menuAck.set(peer.requestMenu());
                    refreshMenu = false;
                    menuIdle = false;
                }
            }

            // STOP can pass a pending frequency ACK. Keep that waiter until
            // it completes. An untagged late ACK must never satisfy a new
            // tune, and one sent before a menu action is not trusted.
            if (auto reply = frequencyAck.take(now, "Timed out waiting for the frequency acknowledgement")) {
                if (!reply->data().empty()) { throw std::runtime_error("Invalid frequency acknowledgement"); }
                if (sentRun == activeRun && sentMenuEpoch == menuEpoch) { acknowledged = sentFrequency; }
            }
            // START waits for outstanding menu work, so it reaches the source
            // the operator selected. Tuning proceeds and is repeated after a
            // menu action sent before START.
            if (request.requested && !streamStarted && menuIdle && acknowledged == request.frequency) {
                if (!isCurrentTune(request)) { continue; }
                peer.prepareStream();
                if (!isCurrentTune(request)) { continue; }
                firstIqBaseline = peer.iqBlocks();
                peer.startStream();
                firstIqDeadline = Clock::now() + kFirstIqTimeout;
                streamStarted = true;
                refreshMenu = true;
            }
            if (request.requested && !frequencyAck.waiter && acknowledged != request.frequency) {
                if (!isCurrentTune(request)) { continue; }
                sentRun = activeRun;
                sentMenuEpoch = menuEpoch;
                sentFrequency = request.frequency;
                frequencyAck.set(peer.sendFrequency(sentFrequency));
            }
            if (streamStarted && m_startedRun != activeRun) {
                if (peer.iqBlocks() != firstIqBaseline) { m_startedRun = activeRun; }
                else if (now >= firstIqDeadline) { throw std::runtime_error("The SDRIAK server did not send IQ after Start"); }
            }

            if (now >= nextStats) {
                m_bufferPercent = peer.getRxPrebufferPercent();
                nextStats = now + 100ms;
            }
            std::unique_lock lock(m_mutex);
            m_changed.wait_for(lock, 20ms, [this, revision] { return m_retired || m_revision != revision; });
        }
    }
}
