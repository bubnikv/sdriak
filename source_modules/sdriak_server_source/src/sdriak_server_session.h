#pragma once

#include "sdriak_server_client.h"

#include <chrono>
#include <deque>

namespace server {
    class Session {
    public:
        using Stream = dsp::stream<dsp::complex_t>;

        struct Options {
            dsp::compression::PCMType sampleType = dsp::compression::PCM_TYPE_I16;
            bool compression = false;
            int prebufferMs = 100;
        };

        struct PlaybackFailure {
            uint64_t playbackId = 0;
            int sourceId = -1;
            std::string reason;
        };

        // The server can still be connecting to its own upstream receiver
        // after START. The default covers its connection, admission, and
        // first-IQ waits.
        static constexpr std::chrono::milliseconds kFirstIqTimeout{25000};

        static std::shared_ptr<Session> open(std::string host, uint16_t port, bool viaProxy,
                                             std::optional<AuthKey> auth, std::shared_ptr<Stream> output,
                                             std::chrono::milliseconds firstIqTimeout = kFirstIqTimeout);
        ~Session();

        // The control owner releases borrows before retiring the session.
        Client* client() const { return m_client.load(); }
        const std::string* error() const { return m_failed ? &m_error : nullptr; }
        void retire();
        // False while a command reply is overdue on a link that is still up.
        bool serverResponding() const { return m_serverResponding.load(); }

        uint64_t play(double frequency, std::vector<Client::MenuAction> startupEdits = {});
        void stop();
        void tune(double frequency);
        bool receivedFirstIq(uint64_t generation) const { return generation && m_startedRun == generation; }
        bool takePlaybackFailure(PlaybackFailure& failure) { return m_playbackFailure.tryTake(failure); }
        void setOptions(Options options);
        int bufferPercent() const { return m_bufferPercent.load(); }
        bool remoteMenuBusy() const { return m_syncMenuActions.load() > 0; }
        // Queues a menu change behind any pending one. False when the queue
        // is full, the session has retired, or Play has locked the source selector.
        bool queueMenuAction(Client::MenuAction action);
        bool queueStartupAction(Client::MenuAction action, std::vector<Client::MenuAction> edits);
        bool startupActionPending() const { return m_startupActionPending.load(); }
        bool takeStartupActionError(std::string& error) { return m_startupActionError.tryTake(error); }
        // The ID of the latest change dropped because its control left the menu.
        bool takeDroppedMenuAction(std::string& id) { return m_droppedMenuAction.tryTake(id); }
        bool takeRejectedStartupEdit(Client::MenuAction& action) { return m_rejectedStartupEdit.tryTake(action); }

    private:
        struct Playback {
            uint64_t generation = 0;
            double frequency = 0.0;
            bool requested = false;
        };

        Session(std::string host, uint16_t port, bool viaProxy, std::optional<AuthKey> auth, std::shared_ptr<Stream> output,
                std::chrono::milliseconds firstIqTimeout);
        void run();
        void service(Client& client);
        void finishStartupAction(std::string error = {});
        bool isCurrentTune(const Playback& request);
        void clearAuth();

        const std::string m_host;
        const uint16_t m_port;
        const bool m_viaProxy;
        std::optional<AuthKey> m_auth;
        const std::shared_ptr<Stream> m_output;
        const std::chrono::milliseconds m_firstIqTimeout;

        std::mutex m_mutex;
        std::condition_variable m_changed;
        std::atomic<bool> m_retired{false};
        std::atomic<Client*> m_client{nullptr};
        std::atomic<bool> m_failed{false};
        std::string m_error;
        uint64_t m_revision = 0;
        Playback m_playback;
        std::optional<Options> m_options;
        std::deque<Client::MenuAction> m_menuActions;
        std::atomic<unsigned> m_syncMenuActions{0};
        std::atomic<bool> m_startupActionPending{false};
        LatestValue<std::string> m_startupActionError;
        std::atomic<uint64_t> m_startedRun{0};
        LatestValue<PlaybackFailure> m_playbackFailure;
        LatestValue<std::string> m_droppedMenuAction;
        LatestValue<Client::MenuAction> m_rejectedStartupEdit;
        std::atomic<int> m_bufferPercent{-1};
        std::atomic<bool> m_serverResponding{true};
    };
}
