#include "owrx_session.h"

#include <signal_path/signal_path.h>
#include <utils/session_worker.h>

#include <algorithm>
#include <cstring>
#include <utility>

namespace owrx {
    namespace {
        using namespace std::chrono_literals;
        constexpr auto kMuteFrom = 120ms;
        constexpr auto kCommitAfter = 200ms;
        constexpr auto kMuteTo = 320ms;
        constexpr auto kGuardWindow = 5s;
        constexpr size_t kMaxMoves = 16;
        constexpr int kRate = OpenWebRxClient::kIqRate;

        SessionWorker& receiverWorker() {
            static auto* const worker = new SessionWorker;
            return *worker;
        }
    }

    Session::Session(std::string url, std::shared_ptr<Stream> output, int bufferMs)
        : m_url(std::move(url)), m_output(std::move(output)), m_initialBufferMs(bufferMs) {
        m_client.onHandshake = [this] { m_connectedAt = Clock::now().time_since_epoch().count(); };
        m_client.onConfig = [this](const auto&, bool changed) {
            if (!m_configAt) { m_configAt = Clock::now().time_since_epoch().count(); }
            if (changed) { m_profileChanged = true; }
        };
        m_client.onError = [this](const auto& reason) { fail("Error: " + reason); };
        m_client.onDisconnected = [this] { fail("Disconnected by the server"); };
        m_client.onIQ = [this](const auto* samples, int count) { receiveIq(samples, count); };
        m_client.onFftRow = [this](const auto* bins, int count) { receiveFft(bins, count); };
    }

    std::shared_ptr<Session> Session::open(std::string url, std::shared_ptr<Stream> output, int bufferMs) {
        auto session = std::shared_ptr<Session>(new Session(std::move(url), std::move(output), bufferMs));
        receiverWorker().submit([session] { session->run(); });
        return session;
    }

    void Session::waitForShutdown() { receiverWorker().waitIdle(); }

    void Session::retire() {
        {
            std::lock_guard lock(m_lifecycleMutex);
            m_retired = true;
            m_raw.stopWriter();
        }
        setWindowActive(false);
        m_changed.notify_one();
    }

    void Session::setBufferMs(int ms) {
        {
            std::lock_guard lock(m_lifecycleMutex);
            m_nextBufferMs = ms;
        }
        m_changed.notify_one();
    }

    void Session::run() {
        if (m_retired) { return; }
        bool linkInitialized = false;
        try {
            m_link.init(&m_raw, m_output.get());
            linkInitialized = true;
            m_link.setSampleRate(kRate);
            int appliedBuffer = m_initialBufferMs;
            m_link.setPrebufferMsec(appliedBuffer, false, false);
            if (!m_retired) {
                m_link.start();
                m_openedAt = Clock::now().time_since_epoch().count();
                m_client.start(m_url);
            }
            for (;;) {
                int nextBuffer;
                {
                    std::unique_lock lock(m_lifecycleMutex);
                    m_changed.wait(lock, [this] { return m_retired || m_nextBufferMs; });
                    if (m_retired) { break; }
                    nextBuffer = *std::exchange(m_nextBufferMs, std::nullopt);
                }
                if (nextBuffer == appliedBuffer) { continue; }
                configureBuffer(nextBuffer);
                appliedBuffer = nextBuffer;
            }
        }
        catch (const std::exception& e) { fail(e.what()); }
        retire();
        m_client.stop();
        if (linkInitialized) { m_link.stop(); }
    }

    void Session::configureBuffer(int ms) {
        const bool replumb = (ms > 0) != m_link.prebuffering();
        if (replumb) { m_raw.stopWriter(); }
        m_link.setPrebufferMsec(ms, true, true);
        if (replumb) {
            std::lock_guard lock(m_lifecycleMutex);
            if (!m_retired) { m_raw.clearWriteStop(); }
        }
        m_bufferedSamples = m_link.bufferedSamples();
    }

    void Session::fail(std::string reason) {
        std::lock_guard lock(m_errorMutex);
        if (m_retired || m_failed) { return; }
        m_error = std::move(reason);
        m_failed = true;
    }

    bool Session::startIq(double offset) {
        std::lock_guard lock(m_controlMutex);
        if (!m_client.startIq(offset)) { return false; }
        ++m_windowGeneration;
        m_moves.clear();
        m_iqRequested = true;
        if (m_windowActive) { m_lastFrame = Clock::now().time_since_epoch().count(); }
        return true;
    }

    bool Session::setOffset(double offset, std::optional<double> window, Clock::time_point now) {
        std::lock_guard lock(m_controlMutex);
        if (!m_client.setOffset(offset)) { return false; }
        if (window && m_windowActive) {
            m_moves.push_back({*window, now});
            if (m_moves.size() > kMaxMoves) { m_moves.pop_front(); }
        }
        return true;
    }

    void Session::setSpectrumView(double centre, double span, bool inverted) {
        std::lock_guard lock(m_controlMutex);
        m_view = {centre, span, inverted};
    }

    void Session::setWindowActive(bool active) {
        std::lock_guard lock(m_controlMutex);
        if (active && m_retired) { return; }
        if (m_windowActive.exchange(active) == active) { return; }
        ++m_windowGeneration;
        m_moves.clear();
        if (active) { m_lastFrame = Clock::now().time_since_epoch().count(); }
    }

    void Session::receiveIq(const dsp::complex_t* samples, int count) {
        if (m_retired || m_failed || count <= 0) { return; }
        {
            std::lock_guard lock(m_controlMutex);
            if (!m_iqRequested) { return; }
        }
        scheduleMoves(Clock::now(), count);
        for (int done = 0; done < count;) {
            const int size = std::min(count - done, m_raw.capacity());
            std::memcpy(m_raw.writeBuf, samples + done, size * sizeof(*samples));
            if (!m_raw.swap(size)) { return; }
            m_hasIq = true;
            m_samplesPushed += size;
            done += size;
        }
        m_bufferedSamples = m_link.bufferedSamples();
        measureArrival(count);
    }

    void Session::receiveFft(const float* bins, int count) {
        if (m_retired || m_failed || count <= 0) { return; }
        m_lastFrame = Clock::now().time_since_epoch().count();
        if (!m_windowActive) { return; }
        SpectrumView view;
        {
            std::lock_guard lock(m_controlMutex);
            view = m_view;
        }
        if (view.span <= 0.0) { return; }
        m_frame.bins.assign(bins, bins + count);
        if (view.inverted) { std::reverse(m_frame.bins.begin(), m_frame.bins.end()); }
        m_frame.startHz = view.centre - view.span / 2.0;
        m_frame.spanHz = view.span;
        m_frame.presentAt = m_link.playoutTime(m_samplesPushed);
        sigpath::iqFrontEnd.pushSpectrum(std::move(m_frame), m_windowActive);
    }

    void Session::scheduleMoves(Clock::time_point now, int count) {
        if (!m_windowActive) { return; }
        bool mute = false;
        std::optional<double> commit;
        uint64_t generation;
        {
            std::lock_guard lock(m_controlMutex);
            generation = m_windowGeneration;
            for (auto& move : m_moves) {
                const auto age = now - move.queuedAt;
                if (age >= kMuteFrom && age <= kMuteTo) { mute = true; }
                if (!move.committed && age >= kCommitAfter) {
                    commit = move.window;
                    move.committed = true;
                }
            }
            while (!m_moves.empty() && now - m_moves.front().queuedAt > kMuteTo && m_moves.front().committed) {
                m_moves.pop_front();
            }
        }
        if (mute) {
            const int length = count + kRate / 100;
            m_link.scheduleMarker(m_samplesPushed, [this, length, generation] {
                sigpath::vfoManager.muteAllFor(length, &m_windowGeneration, generation);
            });
        }
        if (commit) {
            m_link.scheduleMarker(m_samplesPushed, [this, window = *commit, generation] {
                sigpath::vfoManager.commitIQWindowOffset(window, &m_windowGeneration, generation);
            });
        }
    }

    void Session::measureArrival(int count) {
        const auto now = Clock::now();
        if (m_guardStart == Clock::time_point{}) { m_guardStart = now; return; }
        m_guardSamples += count;
        const auto elapsed = now - m_guardStart;
        if (elapsed < kGuardWindow) { return; }
        const auto ratio = static_cast<float>(m_guardSamples / std::chrono::duration<double>(elapsed).count() / kRate);
        m_arrivalRatio = ratio;
        m_slowWindows = ratio < 0.98f ? m_slowWindows + 1 : 0;
        if (m_slowWindows >= 2) { m_linkSlow = true; }
        m_guardStart = now;
        m_guardSamples = 0;
    }
}
