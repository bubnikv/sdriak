#pragma once

#include "sdriak_server_client.h"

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

        static std::shared_ptr<Session> open(std::string host, uint16_t port, bool viaProxy,
                                             std::optional<AuthKey> auth, std::shared_ptr<Stream> output);
        ~Session();

        // The control owner releases borrows before retiring the session.
        Client* client() const { return m_client.load(); }
        const std::string* error() const { return m_failed ? &m_error : nullptr; }
        void retire();

        uint64_t play(double frequency);
        void stop();
        void tune(double frequency);
        bool receivedFirstIq(uint64_t generation) const { return generation && m_startedRun == generation; }
        void setOptions(Options options);
        int bufferPercent() const { return m_bufferPercent.load(); }
        bool remoteMenuBusy() const { return m_syncMenuActions.load() > 0; }
        bool queueMenuAction(Client::MenuAction action);

    private:
        struct Playback {
            uint64_t generation = 0;
            double frequency = 0.0;
            bool requested = false;
        };

        Session(std::string host, uint16_t port, bool viaProxy, std::optional<AuthKey> auth, std::shared_ptr<Stream> output);
        void run();
        void service(Client& client);
        bool isCurrentTune(const Playback& request);
        void clearAuth();

        const std::string m_host;
        const uint16_t m_port;
        const bool m_viaProxy;
        std::optional<AuthKey> m_auth;
        const std::shared_ptr<Stream> m_output;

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
        std::atomic<uint64_t> m_startedRun{0};
        std::atomic<int> m_bufferPercent{-1};
    };
}
