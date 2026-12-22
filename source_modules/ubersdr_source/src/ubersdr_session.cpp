#include "ubersdr_session.h"

#include <signal_path/signal_path.h>
#include <utils/flog.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <iterator>
#include <stdexcept>
#include <utility>

namespace ubersdr {
    namespace {
        using namespace std::chrono_literals;
        constexpr auto kFirstIqTimeout = 12s;
        constexpr auto kEchoTimeout = 2s;
        constexpr auto kGuardWindow = 5s;
        constexpr size_t kMaxPendingTunes = 16;
    }

    IqStream::IqStream(const Endpoint& endpoint, std::shared_ptr<IqOutput> output, std::string mode,
                       double frequency, int rate, int bufferMs, double window, int slot, std::string vfo)
        : m_endpoint(endpoint), m_output(std::move(output)), m_mode(std::move(mode)), m_frequency(frequency),
          m_nominalRate(rate), m_bufferMs(bufferMs), m_slot(slot), m_vfo(std::move(vfo)), m_client(endpoint.sessionId),
          m_raw(slot == 0 ? 8192 : 4096), m_committedWindow(window), m_linkRate(rate) {}

    void IqStream::open() {
        if (m_retired) { return; }
        m_link.init(&m_raw, m_output.get());
        m_linkInitialized = true;
        m_link.setSampleRate(m_nominalRate);
        m_link.setPrebufferMsec(m_bufferMs, false, false);
        m_link.start();
        if (m_retired) { return; }
        m_client.onError = [this](const std::string& error) { fail(error); };
        m_client.onDisconnected = [this] { fail("Disconnected by the server"); };
        m_client.onIQ = [this](const UberSDRClient::PacketInfo& info, const dsp::complex_t* samples, int count) {
            receiveIq(info, samples, count);
        };
        m_client.onStatus = [this](const nlohmann::json& status) { receiveStatus(status); };
        m_openedAt = Clock::now().time_since_epoch().count();
        m_client.start(m_endpoint.baseUrl, m_mode, m_frequency, m_endpoint.password, m_slot, m_endpoint.minMarginDb);
    }

    void IqStream::close() {
        retire();
        m_client.stop();
        if (m_linkInitialized) { m_link.stop(); }
    }

    void IqStream::retire() {
        {
            std::lock_guard lock(m_lifecycleMutex);
            m_retired = true;
        }
        setWindowLive(false);
        m_raw.stopWriter();
        m_lifecycleChanged.notify_all();
    }

    void IqStream::activate() {
        {
            std::lock_guard lock(m_lifecycleMutex);
            m_activated = true;
        }
        m_lifecycleChanged.notify_all();
    }

    void IqStream::runSecondary() {
        try {
            open();
            std::unique_lock lock(m_lifecycleMutex);
            m_lifecycleChanged.wait(lock, [this] { return m_retired.load(); });
        }
        catch (const std::exception& error) { fail(error.what()); }
        close();
    }

    bool IqStream::firstIqTimedOut(Clock::time_point now) const {
        const auto opened = m_openedAt.load();
        return opened != 0 && !sampleRate() && now - Clock::time_point(Clock::duration(opened)) > kFirstIqTimeout;
    }

    void IqStream::fail(std::string reason) {
        if (m_retired || m_failed) { return; }
        m_error = std::move(reason);
        m_failed = true;
    }

    void IqStream::setWindowLive(bool live) {
        if (!live && m_windowLive.exchange(false)) { ++m_windowGeneration; }
        if (live && !m_retired) { m_windowLive = true; }
    }

    bool IqStream::tune(double frequency, double window, Clock::time_point now) {
        std::lock_guard lock(m_tuneMutex);
        if (m_retired || !m_client.tune(frequency, m_mode)) { return false; }
        m_pending.push_back({frequency, window, now, m_windowGeneration.load()});
        if (m_pending.size() > kMaxPendingTunes) { m_pending.pop_front(); }
        return true;
    }

    void IqStream::commitStaleTune(Clock::time_point now) {
        std::optional<PendingTune> stale;
        {
            std::lock_guard lock(m_tuneMutex);
            while (!m_pending.empty() && now - m_pending.front().sentAt > kEchoTimeout) {
                stale = m_pending.front();
                m_pending.pop_front();
            }
        }
        const double committed = m_slot == 0 ? sigpath::vfoManager.committedIQWindowOffset() : m_committedWindow.load();
        if (stale && std::fabs(stale->window - committed) >= 0.5) {
            mute(static_cast<int>(0.04 * sampleRate()), stale->generation);
            commit(stale->window, stale->generation);
        }
    }

    void IqStream::receiveStatus(const nlohmann::json& status) {
        if (m_retired) { return; }
        const auto value = status.find("frequency");
        if (value == status.end() || !value->is_number()) { return; }
        const double frequency = value->get<double>();
        PendingTune matched;
        {
            std::lock_guard lock(m_tuneMutex);
            const auto it = std::find_if(m_pending.begin(), m_pending.end(), [frequency](const auto& tune) {
                return std::fabs(tune.frequency - frequency) < 1.0;
            });
            if (it == m_pending.end()) { return; }
            matched = *it;
            m_pending.erase(m_pending.begin(), std::next(it));
        }
        if (m_slot == 0) { m_echo = matched; m_packetsAfterEcho = 0; }
        else { scheduleSecondaryEcho(matched); }
    }

    void IqStream::schedulePrimaryEcho(uint64_t first, int count) {
        if (!m_echo) { return; }
        const auto tune = *m_echo;
        ++m_packetsAfterEcho;
        if (m_packetsAfterEcho == 1 && std::fabs(tune.window - m_committedWindow.load()) >= 0.5) {
            m_link.scheduleMarker(first, [this, tune, count] { mute(5 * std::max(count, 360), tune.generation); });
        }
        if (m_packetsAfterEcho == 2) {
            m_link.scheduleMarker(first + static_cast<uint64_t>(std::max(0, count - 7)), [this, tune] {
                commit(tune.window, tune.generation);
            });
            m_echo.reset();
        }
    }

    void IqStream::scheduleSecondaryEcho(const PendingTune& tune) {
        const auto& packet = m_previous.count > 0 ? m_previous : m_last;
        const uint64_t end = packet.first + packet.count;
        const int muteSamples = (m_previous.count > 0 ? m_last.count : 0) + 40;
        m_link.scheduleMarker(end > 20 ? end - 20 : 0, [this, muteSamples, tune] { mute(muteSamples, tune.generation); });
        m_link.scheduleMarker(end > 7 ? end - 7 : 0, [this, tune] { commit(tune.window, tune.generation); });
    }

    void IqStream::mute(int samples, uint64_t generation) {
        if (!m_windowLive) { return; }
        auto& vfos = sigpath::vfoManager;
        if (m_slot == 0) { vfos.muteAllFor(samples, &m_windowGeneration, generation); }
        else { vfos.muteVFOFor(m_vfo, samples, &m_windowGeneration, generation); }
    }

    void IqStream::commit(double window, uint64_t generation) {
        if (!m_windowLive || m_windowGeneration != generation) { return; }
        m_committedWindow = window;
        auto& vfos = sigpath::vfoManager;
        if (m_slot == 0) { vfos.commitIQWindowOffset(window, &m_windowGeneration, generation); }
        else { vfos.commitVFOWindowOffset(m_vfo, window, &m_windowGeneration, generation); }
    }

    void IqStream::receiveIq(const UberSDRClient::PacketInfo& info, const dsp::complex_t* samples, int count) {
        if (m_retired || m_failed) { return; }
        if (info.sampleRate > 1000000) { fail("UberSDR reported an unsupported IQ sample rate"); return; }
        if (info.sampleRate > 0 && info.sampleRate != m_linkRate) {
            m_link.setSampleRate(info.sampleRate);
            m_linkRate = info.sampleRate;
        }
        if (!sampleRate()) {
            m_rate = m_linkRate;
            // The decoded packet remains on the receiver thread until the
            // graph owner has applied its rate and attached any VFO input.
            std::unique_lock lock(m_lifecycleMutex);
            m_lifecycleChanged.wait(lock, [this] { return m_activated || m_retired; });
            if (m_retired) { return; }
        }
        m_power = info.basebandPower;
        if (m_slot == 0) {
            recordTime(info.timestampNanos, m_pushed);
            schedulePrimaryEcho(m_pushed, count);
        }
        else {
            m_previous = m_last;
            m_last = {m_pushed, count};
        }
        const bool invert = m_inverted.load();
        for (int done = 0; done < count;) {
            const int size = std::min(count - done, m_raw.capacity());
            if (invert) {
                for (int i = 0; i < size; ++i) { m_raw.writeBuf[i] = {samples[done + i].re, -samples[done + i].im}; }
            }
            else { std::memcpy(m_raw.writeBuf, samples + done, size * sizeof(*samples)); }
            if (!m_raw.swap(size)) { return; }
            m_rate = m_linkRate;
            m_pushed += size;
            done += size;
        }
        if (m_slot == 0) { measureArrival(count); }
    }

    void IqStream::measureArrival(int count) {
        const auto now = Clock::now();
        if (m_guardStart == Clock::time_point{}) { m_guardStart = now; return; }
        m_guardSamples += count;
        const auto elapsed = now - m_guardStart;
        if (elapsed < kGuardWindow) { return; }
        const auto ratio = static_cast<float>(m_guardSamples / std::chrono::duration<double>(elapsed).count() / m_linkRate);
        m_arrivalRatio = ratio;
        m_slowWindows = ratio < 0.98f ? m_slowWindows + 1 : 0;
        if (m_slowWindows >= 2) { m_linkSlow = true; }
        m_guardStart = now;
        m_guardSamples = 0;
    }

    void IqStream::recordTime(uint64_t timestamp, uint64_t index) {
        if (!timestamp) { return; }
        std::lock_guard lock(m_timeMutex);
        m_timeRing[m_timeHead] = {timestamp, index};
        m_timeHead = (m_timeHead + 1) % m_timeRing.size();
        m_timeCount = std::min(m_timeCount + 1, m_timeRing.size());
    }

    Clock::time_point IqStream::playoutAt(uint64_t timestamp) {
        TimeMark lo{}, hi{};
        {
            std::lock_guard lock(m_timeMutex);
            for (size_t i = 0; i < m_timeCount; ++i) {
                const auto& mark = m_timeRing[i];
                if (mark.timestamp <= timestamp && (!lo.timestamp || mark.timestamp > lo.timestamp)) { lo = mark; }
                if (mark.timestamp >= timestamp && (!hi.timestamp || mark.timestamp < hi.timestamp)) { hi = mark; }
            }
        }
        const int rate = sampleRate() > 0 ? sampleRate() : m_nominalRate;
        double index;
        if (lo.timestamp && hi.timestamp > lo.timestamp) {
            index = static_cast<double>(lo.index) + (static_cast<double>(hi.index) - lo.index) *
                static_cast<double>(timestamp - lo.timestamp) / (hi.timestamp - lo.timestamp);
        }
        else if (lo.timestamp) { index = lo.index + (timestamp - lo.timestamp) * 1e-9 * rate; }
        else if (hi.timestamp) { index = hi.index - (hi.timestamp - timestamp) * 1e-9 * rate; }
        else { return Clock::now(); }
        return m_link.playoutTime(static_cast<uint64_t>(std::llround(std::max(0.0, index))));
    }

    ReceiverSession::ReceiverSession(std::string baseUrl, std::string password, bool serverWaterfall, int minMarginDb)
        : m_endpoint{std::move(baseUrl), std::move(password), UberSDRClient::newSessionId(), minMarginDb}, m_useSpectrum(serverWaterfall) {}

    void ReceiverSession::cancel() {
        publishSpectrum(false);
        std::shared_ptr<IqStream> abandoned;
        {
            std::lock_guard lock(m_requestsMutex);
            m_cancelled = true;
            abandoned.swap(m_nextPrimary);
        }
        m_requests.notify_one();
    }

    void ReceiverSession::replacePrimary(std::shared_ptr<IqStream> stream) {
        {
            std::lock_guard lock(m_requestsMutex);
            m_nextPrimary.swap(stream);
        }
        m_requests.notify_one();
    }

    void ReceiverSession::run() {
        if (m_cancelled) { return; }
        try {
            UberSDRClient admissionClient(m_endpoint.sessionId);
            m_admission = admissionClient.admit(m_endpoint.baseUrl, m_endpoint.password, [this] { return m_cancelled.load(); });
            if (m_cancelled) { return; }
            if (!m_admission.allowed) { throw std::runtime_error("Refused: " + m_admission.reason); }
            m_admittedAt = Clock::now();
            m_admitted = true;
            runPrimary();
        }
        catch (const std::exception& error) {
            if (!m_cancelled) {
                m_error = error.what();
                m_failed = true;
            }
        }
        m_spectrum.stop();
    }

    void ReceiverSession::runPrimary() {
        std::shared_ptr<IqStream> current;
        bool spectrumStarted = false;
        try {
            for (;;) {
                std::shared_ptr<IqStream> next;
                {
                    std::unique_lock lock(m_requestsMutex);
                    m_requests.wait(lock, [this] { return m_cancelled || m_nextPrimary; });
                    if (m_cancelled) { break; }
                    next.swap(m_nextPrimary);
                }
                if (current) { current->close(); }
                current = std::move(next);
                if (m_cancelled) { break; }
                current->open();
                std::atomic_store(&m_spectrumPrimary, current);
                if (m_useSpectrum && !spectrumStarted) {
                    m_spectrum.onFrame = [this](const auto& frame) { receiveSpectrum(frame); };
                    m_spectrum.onConfig = [this](const auto& config) {
                        std::lock_guard lock(m_spectrumConfigMutex);
                        m_spectrumConfig = config;
                    };
                    m_spectrum.onError = [this](const std::string& error, int status) {
                        if (status == 429) { m_lastRateLimit = Clock::now().time_since_epoch().count(); }
                        flog::warn("UberSDR spectrum: {} ({})", error, status);
                    };
                    m_spectrum.start(m_endpoint.baseUrl, m_endpoint.sessionId, 0.0, 0.0, m_endpoint.password);
                    spectrumStarted = true;
                }
            }
        }
        catch (...) {
            std::atomic_store(&m_spectrumPrimary, std::shared_ptr<IqStream>{});
            if (current) { current->close(); }
            throw;
        }
        std::atomic_store(&m_spectrumPrimary, std::shared_ptr<IqStream>{});
        if (current) { current->close(); }
    }

    UberSpectrumClient::Config ReceiverSession::spectrumConfig() {
        std::lock_guard lock(m_spectrumConfigMutex);
        return m_spectrumConfig;
    }

    void ReceiverSession::setSpectrumView(double offset, double centre, bool inverted) {
        m_tuningOffset = offset;
        m_centre = centre;
        m_inverted = inverted;
    }

    void ReceiverSession::receiveSpectrum(const UberSpectrumClient::Frame& frame) {
        m_lastFrame = Clock::now().time_since_epoch().count();
        if (!m_publishFrames || frame.count <= 0) { return; }
        const double bandwidth = spectrumConfig().binBandwidth;
        if (bandwidth <= 0.0) { return; }
        m_frame.bins.assign(frame.binsDb, frame.binsDb + frame.count);
        m_frame.spanHz = bandwidth * frame.count;
        const double start = frame.centreHz - (static_cast<double>(frame.count / 2) + 0.5) * bandwidth;
        placeSpectrumFrame(m_frame, start, m_tuningOffset.load(), m_centre.load(), m_inverted.load());
        const auto primary = std::atomic_load(&m_spectrumPrimary);
        m_frame.presentAt = primary ? primary->playoutAt(frame.timestampNanos) : Clock::now();
        sigpath::iqFrontEnd.pushSpectrum(std::move(m_frame), m_publishFrames);
    }
}
