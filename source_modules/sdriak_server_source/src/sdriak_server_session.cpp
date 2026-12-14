#include "sdriak_server_session.h"

#include <utils/session_worker.h>

#include <algorithm>
#include <cmath>
#include <stdexcept>
#include <utility>

namespace server {
    namespace {
        using Clock = std::chrono::steady_clock;
        using namespace std::chrono_literals;
        // A reply past its deadline is still awaited. The wire protocol has no
        // request IDs, so dropping the waiter would let a late reply answer
        // the next request of the same kind. The client's link watchdog
        // closes a connection that carries no traffic, including heartbeats.
        struct PendingAck {
            std::shared_ptr<PacketWaiter> waiter;
            Clock::time_point deadline;

            void set(std::shared_ptr<PacketWaiter> request) {
                if (!request) { throw std::runtime_error("Could not send a command to the SDRIAK server"); }
                waiter = std::move(request);
                deadline = Clock::now() + std::chrono::milliseconds(PROTOCOL_TIMEOUT_MS);
            }

            std::shared_ptr<PacketWaiter> take() {
                if (!waiter || !waiter->await(0)) { return nullptr; }
                return std::exchange(waiter, nullptr);
            }

            bool overdue(Clock::time_point now) const { return waiter && now >= deadline; }
        };
    }

    Session::Session(std::string host, uint16_t port, bool viaProxy, std::optional<AuthKey> auth, std::shared_ptr<Stream> output,
                     std::chrono::milliseconds firstIqTimeout)
        : m_host(std::move(host)), m_port(port), m_viaProxy(viaProxy), m_auth(std::move(auth)), m_output(std::move(output)),
          m_firstIqTimeout(firstIqTimeout) {}

    Session::~Session() { clearAuth(); }

    std::shared_ptr<Session> Session::open(std::string host, uint16_t port, bool viaProxy,
                                           std::optional<AuthKey> auth, std::shared_ptr<Stream> output,
                                           std::chrono::milliseconds firstIqTimeout) {
        static auto* const worker = new SessionWorker;
        auto session = std::shared_ptr<Session>(new Session(std::move(host), port, viaProxy, std::move(auth), std::move(output),
                                                            firstIqTimeout));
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

    static constexpr size_t maxPendingMenuActions = 16;

    uint64_t Session::play(double frequency, std::vector<Client::MenuAction> startupEdits) {
        uint64_t generation;
        {
            std::lock_guard lock(m_mutex);
            if (m_retired || m_startupActionPending || m_menuActions.size() + startupEdits.size() > maxPendingMenuActions) {
                return 0;
            }
            generation = m_playback.generation + 1;
            // Publish the edits and the Play request together. The worker
            // must see the whole batch before it can consider sending START.
            for (auto& action : startupEdits) {
                action.startupRun = generation;
                action.syncRequired = true;
                m_menuActions.push_back(std::move(action));
                ++m_syncMenuActions;
            }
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
            if (m_retired || ((m_playback.requested || m_startupActionPending) && action.id == SERVER_SOURCE_SELECTOR_ID)) {
                return false;
            }
            // Repeated changes to one control collapse into the latest value
            // when nothing else was queued in between. Presses are events and
            // always keep their own entry.
            if (!m_menuActions.empty() && !action.startupSource && !m_menuActions.back().startupSource &&
                !action.event && !m_menuActions.back().event
                && m_menuActions.back().id == action.id) {
                auto& queued = m_menuActions.back();
                if (action.syncRequired && !queued.syncRequired) { ++m_syncMenuActions; }
                queued.syncRequired = queued.syncRequired || action.syncRequired;
                queued.value = std::move(action.value);
            }
            else {
                if (m_menuActions.size() >= maxPendingMenuActions) { return false; }
                const bool sync = action.syncRequired;
                m_menuActions.push_back(std::move(action));
                if (sync) { ++m_syncMenuActions; }
            }
            ++m_revision;
        }
        m_changed.notify_one();
        return true;
    }

    bool Session::queueStartupAction(Client::MenuAction action, std::vector<Client::MenuAction> edits) {
        edits.push_back(std::move(action));
        {
            std::lock_guard lock(m_mutex);
            if (m_retired || m_playback.requested || m_startupActionPending ||
                m_menuActions.size() + edits.size() > maxPendingMenuActions) { return false; }
            m_startupActionPending = true;
            for (auto& item : edits) {
                item.startupActionBatch = true;
                item.syncRequired = true;
                m_menuActions.push_back(std::move(item));
                ++m_syncMenuActions;
            }
            ++m_revision;
        }
        m_changed.notify_one();
        return true;
    }

    void Session::finishStartupAction(std::string error) {
        std::lock_guard lock(m_mutex);
        const auto count = m_menuActions.size();
        m_menuActions.erase(std::remove_if(m_menuActions.begin(), m_menuActions.end(),
                                           [](const Client::MenuAction& item) { return item.startupActionBatch; }),
                            m_menuActions.end());
        m_syncMenuActions -= static_cast<unsigned>(count - m_menuActions.size());
        if (!error.empty()) { m_startupActionError.publish(std::move(error)); }
        m_startupActionPending = false;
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
        int startedSourceId = -1;
        bool refreshMenu = false;
        bool menuActionInFlight = false;
        std::optional<Client::MenuAction> startupInFlight;
        uint64_t firstIqBaseline = 0;
        Clock::time_point firstIqDeadline{};
        Clock::time_point nextStats{};
        std::optional<Options> appliedOptions;

        // A failed run ends playback and keeps the connection, so the
        // operator can press Play again without reconnecting.
        const auto failRun = [&](std::string reason) {
            const int sourceId = streamStarted ? startedSourceId : peer.remoteSourceId();
            streamStarted = false;
            acknowledged.reset();
            m_startedRun = 0;
            refreshMenu = true;
            peer.prepareStream(); // Reset the prebuffer after the failed run.
            std::lock_guard lock(m_mutex);
            if (!m_retired && m_playback.requested && m_playback.generation == activeRun) {
                m_playback.requested = false;
                ++m_revision;
                m_playbackFailure.publish({activeRun, sourceId, std::move(reason)});
            }
        };

        while (!m_retired) {
            if (peer.serverBusy) { throw std::runtime_error("Server busy"); }
            if (!peer.isOpen()) {
                const auto* upstreamError = peer.upstreamError();
                throw std::runtime_error(upstreamError ? *upstreamError : "Disconnected from the SDRIAK server");
            }

            Client::SourceFailure failure;
            if (peer.takeSourceFailure(failure) && streamStarted && failure.playbackId == activeRun) {
                failRun(std::move(failure.reason));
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
            if (auto reply = menuAck.take()) {
                bool accepted = false;
                if (!peer.applyMenu(reply->data(), startupInFlight ? &*startupInFlight : nullptr, &accepted)) {
                    throw std::runtime_error(unreadableSourceMenu);
                }
                auto startup = std::exchange(startupInFlight, std::nullopt);
                const bool rejectedPlayEdit = startup && !accepted && startup->startupRun &&
                    startup->startupRun == activeRun && request.requested;
                const bool actionBatch = startup && startup->startupActionBatch;
                const bool completedAction = actionBatch && startup->startupAction;
                std::string rejection;
                if (rejectedPlayEdit || (actionBatch && !accepted)) { rejection = startup->rejection; }
                if (startup && !startup->startupAction && !accepted && (!startup->startupRun || rejectedPlayEdit)) {
                    m_rejectedStartupEdit.publish(std::move(*startup));
                }
                if (menuActionInFlight) { --m_syncMenuActions; }
                menuActionInFlight = false;
                if (rejectedPlayEdit) {
                    failRun(rejection.empty()
                        ? "The server did not accept a startup setting. Review the highlighted field before pressing Play again"
                        : std::move(rejection));
                    continue;
                }
                if (actionBatch && !accepted) {
                    finishStartupAction(rejection.empty() ? "The server did not accept the connection settings" : std::move(rejection));
                }
                else if (completedAction) { finishStartupAction(); }
            }
            bool menuIdle = !menuAck.waiter;
            if (menuIdle) {
                std::optional<Client::MenuAction> action;
                bool queueEmpty;
                {
                    std::lock_guard lock(m_mutex);
                    // This pass must use the same Play or Stop request as the
                    // queue, including startup edits added since the snapshot.
                    if (m_playback.generation != activeRun) { continue; }
                    if (!m_menuActions.empty()) {
                        action = std::move(m_menuActions.front());
                        m_menuActions.pop_front();
                    }
                    queueEmpty = m_menuActions.empty();
                }
                menuIdle = !action && queueEmpty;
                if (action && action->startupRun && (!request.requested || action->startupRun != activeRun)) {
                    --m_syncMenuActions;
                    continue;
                }
                // A change queued against an older menu is dropped when the
                // menu received since no longer has its control.
                // Ask the server for the result of a queued startup action,
                // even if its button left the menu while the edits were syncing.
                if (action && ((!action->startupAction && !peer.menuHasControl(action->id)) ||
                    (action->startupSource && action->startupSource != peer.remoteSourceId()))) {
                    if (action->syncRequired) { --m_syncMenuActions; }
                    if (action->startupActionBatch) {
                        finishStartupAction("The remote source changed before Connect could run");
                        continue;
                    }
                    if (action->startupRun) {
                        failRun("The remote source changed before its startup settings could be applied");
                        continue;
                    }
                    m_droppedMenuAction.publish(std::move(action->id));
                    action.reset();
                    menuIdle = queueEmpty;
                }
                if (action) {
                    // Before START, a frequency acknowledged earlier may
                    // belong to a source this action replaces. Tune again.
                    if (!streamStarted) {
                        ++menuEpoch;
                        acknowledged.reset();
                    }
                    menuActionInFlight = action->syncRequired;
                    if (action->startupSource) { startupInFlight = *action; }
                    auto waiter = peer.sendMenuAction(std::move(*action));
                    if (!waiter && startupInFlight) {
                        auto startup = std::exchange(startupInFlight, std::nullopt);
                        --m_syncMenuActions;
                        menuActionInFlight = false;
                        if (startup->startupActionBatch) { finishStartupAction("Could not send connection settings to the SDRIAK server"); }
                        else if (startup->startupRun) { failRun("Could not send startup settings to the SDRIAK server"); }
                        else { m_droppedMenuAction.publish(std::move(startup->id)); }
                        continue;
                    }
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
            if (auto reply = frequencyAck.take()) {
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
                if (!peer.startStream(activeRun)) { throw std::runtime_error("Could not start the SDRIAK server stream"); }
                startedSourceId = peer.remoteSourceId();
                firstIqDeadline = Clock::now() + m_firstIqTimeout;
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
                else if (now >= firstIqDeadline) {
                    peer.stopStream();
                    failRun("The SDRIAK server did not send IQ after Start");
                }
            }
            m_serverResponding = !frequencyAck.overdue(now) && !menuAck.overdue(now);

            if (now >= nextStats) {
                m_bufferPercent = peer.getRxPrebufferPercent();
                nextStats = now + 100ms;
            }
            std::unique_lock lock(m_mutex);
            m_changed.wait_for(lock, 20ms, [this, revision] { return m_retired || m_revision != revision; });
        }
    }
}
