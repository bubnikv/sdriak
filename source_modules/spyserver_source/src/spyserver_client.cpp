#include <spyserver_client.h>
#include <volk/volk.h>
#include <algorithm>
#include <cstring>
#include <chrono>
#include <stdexcept>
#include <utility>
#include <utils/flog.h>
#include <utils/proxy.h>

using namespace std::chrono_literals;

namespace spyserver {
    SpyServerClientClass::SpyServerClientClass(net::Conn conn, dsp::stream<dsp::complex_t>* out,
                                             bool publishIq, Callbacks callbacks)
        : client(std::move(conn)), m_callbacks(std::move(callbacks)),
          readBuf(new uint8_t[SPYSERVER_MAX_MESSAGE_BODY_SIZE]), m_acceptIq(publishIq), output(out) {
        if (!sendHandshake("SDRIAK")) { throw std::runtime_error("Could not send SpyServer handshake"); }
        client->setLivenessChecks(5, 2, 3, 10000);
        if (publishIq) { output->clearWriteStop(); }
        m_controlThread = std::thread(&SpyServerClientClass::controlLoop, this);
        try {
            m_receiveThread = std::thread(&SpyServerClientClass::receiveLoop, this);
        }
        catch (...) {
            close();
            throw;
        }
    }

    SpyServerClientClass::~SpyServerClientClass() {
        close();
    }

    std::optional<uint64_t> SpyServerClientClass::tryStartStream() {
        std::unique_lock lock(m_iqMtx, std::try_to_lock);
        if (!lock || !isOpen()) { return std::nullopt; }
        const auto baseline = m_samplesPublished.load();
        output->clearWriteStop();
        m_acceptIq = true;
        setSetting(SPYSERVER_SETTING_STREAMING_ENABLED, true);
        return baseline;
    }

    void SpyServerClientClass::stopStream() {
        m_acceptIq = false;
        output->stopWriter();
        setSetting(SPYSERVER_SETTING_STREAMING_ENABLED, false);
    }

    void SpyServerClientClass::close() {
        if (m_closing.exchange(true)) { return; }
        {
            std::lock_guard lock(m_controlMtx);
            m_stopControl = true;
        }
        m_controlCv.notify_one();
        output->stopWriter();
        client->close();
        if (m_receiveThread.joinable()) { m_receiveThread.join(); }
        if (m_controlThread.joinable()) { m_controlThread.join(); }
    }

    bool SpyServerClientClass::isOpen() const {
        return !m_closing && m_failure == Failure::None;
    }

    const char* SpyServerClientClass::failureReason() const {
        switch (m_failure.load()) {
            case Failure::PeerClosed: return "SpyServer closed the connection";
            case Failure::WriteFailed: return "Could not send a SpyServer command";
            case Failure::QueueFull: return "SpyServer command queue is full";
            case Failure::InvalidMessage: return "SpyServer sent an invalid message";
            case Failure::UnsupportedIq: return "SpyServer sent unsupported 24-bit IQ";
            case Failure::None: return "";
        }
        return "";
    }

    void SpyServerClientClass::notifyProgress() const {
        if (m_callbacks.progress) { m_callbacks.progress(); }
    }

    void SpyServerClientClass::fail(Failure failure) {
        {
            std::lock_guard lock(deviceInfoMtx);
            auto expected = Failure::None;
            if (m_closing || !m_failure.compare_exchange_strong(expected, failure)) { return; }
        }
        deviceInfoCnd.notify_all();
        notifyProgress();
    }

    int SpyServerClientClass::computeDigitalGain(int serverBits, int deviceGain, int decimationId) {
        if (devInfo.DeviceType == SPYSERVER_DEVICE_AIRSPY_ONE) {
            return (devInfo.MaximumGainIndex - deviceGain) + (decimationId * 3.01f);
        }
        else if (devInfo.DeviceType == SPYSERVER_DEVICE_AIRSPY_HF) {
            return decimationId * 3.01f;
        }
        else if (devInfo.DeviceType == SPYSERVER_DEVICE_RTLSDR) {
            return decimationId * 3.01f;
        }
        else {
            // Error, unknown device
            return -1;
        }
    }

    bool SpyServerClientClass::waitForDevInfo(int timeoutMS, const std::atomic<bool>* cancelled) {
        std::unique_lock lck(deviceInfoMtx);
        const auto deadline = Clock::now() + timeoutMS * 1ms;
        while (!deviceInfoAvailable && isOpen() && !(cancelled && *cancelled)) {
            const auto now = Clock::now();
            if (now >= deadline) { break; }
            deviceInfoCnd.wait_until(lck, cancelled ? (std::min)(deadline, now + 25ms) : deadline);
        }
        return deviceInfoAvailable && isOpen() && !(cancelled && *cancelled);
    }

    bool SpyServerClientClass::sendCommand(uint32_t command, const void* data, int len) {
        const SpyServerCommandHeader header{command, (uint32_t)len};
        writeBuf.resize(sizeof(header) + len);
        memcpy(writeBuf.data(), &header, sizeof(header));
        if (len > 0) { memcpy(writeBuf.data() + sizeof(header), data, len); }
        return client->write((int)writeBuf.size(), writeBuf.data());
    }

    void SpyServerClientClass::ping(std::function<void(bool, uint64_t)> onPong) {
        enqueueControl({0, 0, std::move(onPong)});
    }

    void SpyServerClientClass::enqueueControl(Control control) {
        std::unique_lock lock(m_controlMtx);
        if (m_stopControl || !isOpen()) { return; }
        if (!control.onPong && control.setting != SPYSERVER_SETTING_STREAMING_ENABLED && !m_controls.empty()
            && !m_controls.back().onPong && m_controls.back().setting == control.setting) {
            m_controls.back().value = control.value;
        }
        else if (m_controls.size() < 128) {
            m_controls.push_back(std::move(control));
        }
        else {
            m_stopControl = true;
            m_controls.clear();
            lock.unlock();
            fail(Failure::QueueFull);
        }
        m_controlCv.notify_one();
    }

    void SpyServerClientClass::controlLoop() {
        for (;;) {
            Control control;
            {
                std::unique_lock lock(m_controlMtx);
                m_controlCv.wait(lock, [this] { return m_stopControl || !m_controls.empty(); });
                if (m_stopControl) { return; }
                control = std::move(m_controls.front());
                m_controls.pop_front();
            }
            if (control.onPong) {
                {
                    std::lock_guard lock(m_pingMtx);
                    m_pings.push_back({Clock::now(), std::move(control.onPong)});
                }
                if (!sendCommand(SPYSERVER_CMD_PING, nullptr, 0)) { fail(Failure::WriteFailed); return; }
            }
            else {
                const SpyServerSettingTarget target{control.setting, control.value};
                if (!sendCommand(SPYSERVER_CMD_SET_SETTING, &target, sizeof(target))) { fail(Failure::WriteFailed); return; }
            }
        }
    }

    void SpyServerClientClass::handlePong() {
        PendingPing p;
        {
            std::lock_guard lck(m_pingMtx);
            if (m_pings.empty()) { return; }
            p = std::move(m_pings.front());
            m_pings.pop_front();
        }
        if (p.onPong) { p.onPong(true, m_samplesPublished.load()); }
    }

    void SpyServerClientClass::expirePings() {
        std::vector<PendingPing> expired;
        {
            std::lock_guard lck(m_pingMtx);
            const auto deadline = Clock::now() - kPongTimeout;
            while (!m_pings.empty() && m_pings.front().sentAt < deadline) {
                expired.push_back(std::move(m_pings.front()));
                m_pings.pop_front();
            }
        }
        for (auto& p : expired) {
            if (p.onPong) { p.onPong(false, m_samplesPublished.load()); }
        }
    }

    bool SpyServerClientClass::clientSync(SpyServerClientSync& out) const {
        std::lock_guard lck(m_syncMtx);
        out = m_sync;
        return m_syncValid;
    }

    SpyServerClientClass::IqMeter SpyServerClientClass::readIqMeter() {
        std::lock_guard lck(m_meterMtx);
        IqMeter m = m_meter;
        m_meter = IqMeter();
        return m;
    }

    void SpyServerClientClass::meterUInt8(const uint8_t* data, size_t values) {
        int peak = 0;
        uint64_t railed = 0;
        for (size_t i = 0; i < values; i++) {
            const int v = (int)data[i] - 128;
            peak = (std::max)(peak, v < 0 ? -v : v);
            if (data[i] == 0 || data[i] == 255) { railed++; }
        }
        std::lock_guard lck(m_meterMtx);
        m_meter.peak = (std::max)(m_meter.peak, (float)peak / 128.0f);
        m_meter.railed += railed;
        m_meter.values += values;
    }

    void SpyServerClientClass::meterInt16(const int16_t* data, size_t values) {
        int peak = 0;
        uint64_t railed = 0;
        for (size_t i = 0; i < values; i++) {
            const int v = data[i];
            peak = (std::max)(peak, v < 0 ? -v : v);
            if (v >= 32767 || v <= -32767) { railed++; }
        }
        std::lock_guard lck(m_meterMtx);
        m_meter.peak = (std::max)(m_meter.peak, (float)peak / 32768.0f);
        m_meter.railed += railed;
        m_meter.values += values;
    }

    void SpyServerClientClass::handleFft(const uint8_t* data, int count) {
        if (!m_callbacks.fft || count <= 0) { return; }
        // Measured: a larger offset brightens the bins (byte = 255 * (dB +
        // offset + range) / range), the reverse of jp's reconstruction.
        const float offset = (float)m_fftDbOffset.load();
        const float range = (float)m_fftDbRange.load();
        m_fftDb.resize((size_t)count);
        for (int i = 0; i < count; i++) {
            m_fftDb[(size_t)i] = -offset - range * (1.0f - (float)data[i] / 255.0f);
        }
        FftFrame frame;
        frame.bins = m_fftDb.data();
        frame.count = count;
        frame.arrival = Clock::now();
        frame.iqIndex = m_samplesPublished.load();
        m_callbacks.fft(frame);
    }

    bool SpyServerClientClass::sendHandshake(std::string appName) {
        int totSize = sizeof(SpyServerClientHandshake) + appName.size();
        uint8_t* buf = new uint8_t[totSize];

        SpyServerClientHandshake* cmdHandshake = (SpyServerClientHandshake*)buf;
        cmdHandshake->ProtocolVersion = SPYSERVER_PROTOCOL_VERSION;

        memcpy(&buf[sizeof(SpyServerClientHandshake)], appName.c_str(), appName.size());
        const bool sent = sendCommand(SPYSERVER_CMD_HELLO, buf, totSize);
        delete[] buf;
        return sent;
    }

    void SpyServerClientClass::setSetting(uint32_t setting, uint32_t arg) {
        enqueueControl({setting, arg, {}});
    }

    void SpyServerClientClass::receiveLoop() {
        while (isOpen()) {
            SpyServerMessageHeader header{};
            if (client->read(sizeof(header), reinterpret_cast<uint8_t*>(&header)) <= 0) {
                fail(Failure::PeerClosed);
                return;
            }
            // BodySize comes from the peer and readBuf has a fixed capacity.
            if (header.BodySize > SPYSERVER_MAX_MESSAGE_BODY_SIZE) {
                fail(Failure::InvalidMessage);
                return;
            }
            if (header.BodySize > 0 && client->read((int)header.BodySize, readBuf.get()) <= 0) {
                fail(Failure::PeerClosed);
                return;
            }
            handleMessage(header);
        }
    }

    void SpyServerClientClass::handleMessage(const SpyServerMessageHeader& header) {
        const uint32_t bodySize = header.BodySize;
        int mtype = header.MessageType & 0xFFFF;
        int mflags = (header.MessageType & 0xFFFF0000) >> 16;

        // Publish sampCount samples in pieces no larger than the output stream
        // holds. A full 1 MiB 8-bit message is 524288 samples, more than a
        // stream on 32-bit Android (and twice what one did at 262144 anywhere).
        // convert(offset, n, dst) writes samples [offset, offset + n).
        auto publish = [this](int sampCount, auto convert) {
            if (!m_acceptIq || !isOpen()) { return; }
            std::lock_guard lock(m_iqMtx);
            if (!m_acceptIq || !isOpen()) { return; }
            dsp::stream<dsp::complex_t>* out = output;
            m_lastMessageSamples = (std::min)(sampCount, out->capacity());
            for (int done = 0; done < sampCount && m_acceptIq && isOpen();) {
                const int n = (std::min)(sampCount - done, out->capacity());
                convert(done, n, out->writeBuf);
                m_position.fireBefore(m_samplesPublished.load() + n);
                if (!out->swap(n)) { return; }
                if (m_samplesPublished.fetch_add((uint64_t)n) == 0) { notifyProgress(); }
                done += n;
            }
        };

        expirePings();

        if (mtype == SPYSERVER_MSG_TYPE_DEVICE_INFO) {
            {
                // A short body leaves the remaining fields zero instead of
                // reading bytes left over from an earlier message.
                SpyServerDeviceInfo info{};
                memcpy(&info, readBuf.get(), (std::min)((size_t)bodySize, sizeof(info)));
                std::lock_guard lck(deviceInfoMtx);
                if (deviceInfoAvailable) { return; }
                devInfo = info;
                deviceInfoAvailable = true;
            }
            deviceInfoCnd.notify_all();
        }
        else if (mtype == SPYSERVER_MSG_TYPE_CLIENT_SYNC) {
            SpyServerClientSync sync{};
            memcpy(&sync, readBuf.get(), (std::min)((size_t)bodySize, sizeof(sync)));
            {
                std::lock_guard lck(m_syncMtx);
                m_sync = sync;
                m_syncValid = true;
            }
            m_canControl = (sync.CanControl != 0);
            m_syncCount.fetch_add(1);
        }
        else if (mtype == SPYSERVER_MSG_TYPE_PONG) {
            handlePong();
        }
        else if (mtype == SPYSERVER_MSG_TYPE_UINT8_FFT) {
            handleFft(readBuf.get(), (int)bodySize);
        }
        else if (mtype == SPYSERVER_MSG_TYPE_DINT4_FFT) {
            if (!m_dint4Logged) {
                m_dint4Logged = true;
                flog::warn("SpyServer: DINT4 FFT frames are not supported, ignoring them");
            }
        }
        else if (mtype == SPYSERVER_MSG_TYPE_UINT8_IQ) {
            const int sampCount = (int)(bodySize / (sizeof(uint8_t) * 2));
            const float gain = pow(10, (double)mflags / 20.0);
            const float scale = 1.0f / (gain * 128.0f);
            const uint8_t* src = readBuf.get();
            meterUInt8(src, (size_t)sampCount * 2);
            publish(sampCount, [src, scale](int offset, int n, dsp::complex_t* dst) {
                const uint8_t* in = &src[2 * offset];
                for (int i = 0; i < n; i++) {
                    dst[i].re = ((float)in[2 * i] - 128.0f) * scale;
                    dst[i].im = ((float)in[(2 * i) + 1] - 128.0f) * scale;
                }
            });
        }
        else if (mtype == SPYSERVER_MSG_TYPE_INT16_IQ) {
            const int sampCount = (int)(bodySize / (sizeof(int16_t) * 2));
            const float gain = pow(10, (double)mflags / 20.0);
            const int16_t* src = (const int16_t*)readBuf.get();
            meterInt16(src, (size_t)sampCount * 2);
            publish(sampCount, [src, gain](int offset, int n, dsp::complex_t* dst) {
                volk_16i_s32f_convert_32f((float*)dst, &src[2 * offset], 32768.0 * gain, n * 2);
            });
        }
        else if (mtype == SPYSERVER_MSG_TYPE_INT24_IQ) {
            fail(Failure::UnsupportedIq);
            return;
        }
        else if (mtype == SPYSERVER_MSG_TYPE_FLOAT_IQ) {
            const int sampCount = (int)(bodySize / sizeof(dsp::complex_t));
            const float gain = pow(10, (double)mflags / 20.0);
            const float* src = (const float*)readBuf.get();
            publish(sampCount, [src, gain](int offset, int n, dsp::complex_t* dst) {
                volk_32f_s32f_multiply_32f((float*)dst, &src[2 * offset], gain, n * 2);
            });
        }
    }

    SpyServerClient connect(std::string host, uint16_t port, dsp::stream<dsp::complex_t>* out,
                            int timeoutMS, bool viaProxy, bool publishIq,
                            SpyServerClientClass::Callbacks callbacks) {
        net::Conn conn = viaProxy ? net::proxy::connect(host, port, timeoutMS) : net::connect(host, port, timeoutMS);
        if (!conn) { return nullptr; }
        return std::make_unique<SpyServerClientClass>(std::move(conn), out, publishIq, std::move(callbacks));
    }
}
