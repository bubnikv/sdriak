#include "hermes.h"
#include <utils/flog.h>
#include <algorithm>
#include <chrono>

namespace hermes {
    const int SAMPLERATE_LIST[] = {
        48000,
        96000,
        192000,
        384000
    };

    Client::Client(std::shared_ptr<net::Socket> sock) {
        this->sock = sock;

        // Start worker
        workerThread = std::thread(&Client::worker, this);
    }

    void Client::close() {
        sock->close();

        // Wait for worker to exit
        out.stopWriter();
        if (workerThread.joinable()) { workerThread.join(); }
        out.clearWriteStop();
    }

    void Client::start() {
        // Start metis stream
        for (int i = 0; i < HERMES_METIS_REPEAT; i++) {
            sendMetisControl((MetisControl)(METIS_CTRL_IQ | METIS_CTRL_NO_WD));
        }
    }

    void Client::stop() {
        for (int i = 0; i < HERMES_METIS_REPEAT; i++) {
            sendMetisControl(METIS_CTRL_NONE);
        }
    }

    void Client::setSamplerate(HermesLiteSamplerate samplerate) {
        writeReg(0, (uint32_t)samplerate << 24);
        blockSize = dsp::sourceBlockSize(SAMPLERATE_LIST[samplerate], out);
    }

    void Client::setFrequency(double freq) {
        this->freq = freq;
        writeReg(HL_REG_TX1_NCO_FREQ, freq);
        autoFilters(freq);
    }

    void Client::setGain(int gain) {
        writeReg(HL_REG_RX_LNA, gain | (1 << 6));
    }

    void Client::autoFilters(double freq) {
        uint8_t filt = (freq >= 3000000.0) ? (1 << 6) : 0;
        
        if (freq <= 2000000.0) {
            filt |= (1 << 0);
        }
        else if (freq <= 4000000.0) {
            filt |= (1 << 1);
        }
        else if (freq <= 7300000.0) {
            filt |= (1 << 2);
        }
        else if (freq <= 14350000.0) {
            filt |= (1 << 3);
        }
        else if (freq <= 21450000.0) {
            filt |= (1 << 4);
        }
        else if (freq <= 29700000.0) {
            filt |= (1 << 5);
        }

        // Write only if the config actually changed
        if (filt != lastFilt) {
            lastFilt = filt;

            flog::warn("Setting filters");

            // Set direction and wait for things to be processed
            writeI2C(I2C_PORT_2, 0x20, 0x00, 0x00);

            // Set pins
            writeI2C(I2C_PORT_2, 0x20, 0x0A, filt);
        }
    }

    void Client::sendMetisUSB(uint8_t endpoint, void* frame0, void* frame1) {
        // Build packet
        uint32_t seq = usbSeq++;
        MetisUSBPacket pkt;
        pkt.hdr.signature = htons(HERMES_METIS_SIGNATURE);
        pkt.hdr.type = METIS_PKT_USB;
        pkt.endpoint = endpoint;
        pkt.seq = htonl(seq);
        if (frame0) { memcpy(pkt.frame[0], frame0, 512); }
        else { memset(pkt.frame[0], 0, 512); }
        if (frame1) { memcpy(pkt.frame[1], frame1, 512); }
        else { memset(pkt.frame[1], 0, 512); }

        // Send packet
        sock->send((uint8_t*)&pkt, sizeof(pkt));
    }

    void Client::sendMetisControl(MetisControl ctrl) {
        // Build packet
        MetisControlPacket pkt;
        pkt.hdr.signature = htons(HERMES_METIS_SIGNATURE);
        pkt.hdr.type = METIS_PKT_CONTROL;
        pkt.ctrl = ctrl;

        // Send packet
        sock->send((uint8_t*)&pkt, sizeof(pkt));
    }

    uint32_t Client::readReg(uint8_t addr) {
        uint8_t frame[512];
        memset(frame, 0, sizeof(frame));

        HPSDRUSBHeader* hdr = (HPSDRUSBHeader*)frame;
        hdr->sync[0] = HERMES_HPSDR_USB_SYNC;
        hdr->sync[1] = HERMES_HPSDR_USB_SYNC;
        hdr->sync[2] = HERMES_HPSDR_USB_SYNC;
        hdr->c0 = (addr << 1) | (1 << 7);

        sendMetisUSB(2, frame);

        // TODO: Wait for response

        return 0;
    }

    void Client::writeReg(uint8_t addr, uint32_t val) {
        uint8_t frame[512];
        memset(frame, 0, sizeof(frame));

        HPSDRUSBHeader* hdr = (HPSDRUSBHeader*)frame;
        hdr->sync[0] = HERMES_HPSDR_USB_SYNC;
        hdr->sync[1] = HERMES_HPSDR_USB_SYNC;
        hdr->sync[2] = HERMES_HPSDR_USB_SYNC;
        hdr->c0 = addr << 1;
        *(uint32_t*)hdr->c = htonl(val);

        sendMetisUSB(2, frame);
    }

    void Client::writeI2C(I2CPort port, uint8_t addr, uint8_t reg, uint8_t data) {
        uint32_t wdata = data;
        wdata |= reg << 8;
        wdata |= (addr & 0x7F) << 16;
        wdata |= 1 << 23;
        wdata |= 0x06 << 24;
        writeReg(HL_REG_I2C_1 + port, wdata);
#ifdef _WIN32
            Sleep(HERMES_I2C_DELAY);
#else
            usleep(HERMES_I2C_DELAY*1000);
#endif
    }

    void Client::worker() {
        uint8_t rbuf[2048];
        MetisUSBPacket* pkt = (MetisUSBPacket*)rbuf;
        int sampleCount = 0;
        // Time spent waiting for packets since the last valid frame. The worker
        // blocked in the stream or a suspended computer is not a silent device.
        using Clock = std::chrono::steady_clock;
        constexpr Clock::duration maxWait = std::chrono::milliseconds(HERMES_RX_POLL_MS);
        Clock::duration silence{};

        while (true) {
            const auto waitStart = Clock::now();
            int len = sock->recv(rbuf, 2048, false, HERMES_RX_POLL_MS);
            silence += std::min(Clock::now() - waitStart, maxWait);
            if (len < 0 || !sock->isOpen()) {
                // Also the way out after close(), when nobody reads the reason.
                m_error = "The connection to the Hermes device failed";
                break;
            }
            if (silence >= std::chrono::milliseconds(HERMES_RX_SILENT_MS)) {
                m_error = m_receivedIq ? "The Hermes device stopped sending IQ" : "The Hermes device did not answer";
                break;
            }

            // Ignore anything shorter than a full USB packet: its frames would
            // be decoded from whatever an earlier packet left in rbuf.
            if (len < (int)sizeof(MetisUSBPacket)) { continue; }

            // Ignore anything that's not a USB packet with receiver IQ
            if (htons(pkt->hdr.signature) != HERMES_METIS_SIGNATURE || pkt->hdr.type != METIS_PKT_USB ||
                pkt->endpoint != HERMES_IQ_ENDPOINT) {
                continue;
            }

            // Parse frames
            for (int frn = 0; frn < 2; frn++) {
                uint8_t* frame = pkt->frame[frn];
                HPSDRUSBHeader* hdr = (HPSDRUSBHeader*)frame;

                // Make sure this is a valid frame by checking the sync
                if (hdr->sync[0] != 0x7F || hdr->sync[1] != 0x7F || hdr->sync[2] != 0x7F) {
                    continue;
                }
                silence = {};

                // Check if this is a response
                if (hdr->c0 & (1 << 7)) {
                    uint8_t reg = (hdr->c0 >> 1) & 0x3F;
                    flog::warn("Got response! Reg={0}, Seq={1}", reg, (uint32_t)htonl(pkt->seq));
                }

                // Frames accumulate in writeBuf until blockSize is reached;
                // publish what is there first if this frame would not fit.
                if (sampleCount > 0 && sampleCount + HERMES_SAMPLES_PER_FRAME > out.capacity()) {
                    if (!out.swap(sampleCount)) { return; }
                    sampleCount = 0;
                }

                // Decode and save IQ to buffer
                uint8_t* iq = &frame[8];
                dsp::complex_t* writeBuf = &out.writeBuf[sampleCount];
                for (int i = 0; i < HERMES_SAMPLES_PER_FRAME; i++) {
                    // Convert to 32bit
                    int32_t si = ((uint32_t)iq[(i*8) + 0] << 16) | ((uint32_t)iq[(i*8) + 1] << 8) | (uint32_t)iq[(i*8) + 2];
                    int32_t sq = ((uint32_t)iq[(i*8) + 3] << 16) | ((uint32_t)iq[(i*8) + 4] << 8) | (uint32_t)iq[(i*8) + 5];
                    
                    // Sign extend
                    si = (si << 8) >> 8;
                    sq = (sq << 8) >> 8;

                    // Convert to float (IQ swapped for some reason)
                    writeBuf[i].im = (float)si / (float)0x1000000;
                    writeBuf[i].re = (float)sq / (float)0x1000000;
                }
                sampleCount += HERMES_SAMPLES_PER_FRAME;

                // If enough samples are in the buffer, send to stream
                if (sampleCount >= blockSize) {
                    if (!out.swap(sampleCount)) { return; }
                    sampleCount = 0;
                    m_receivedIq = true;
                }
            }
        }
    }

    std::shared_ptr<Client> open(std::string host, int port) {
        return open(net::Address(host, port));
    }

    std::shared_ptr<Client> open(const net::Address& addr) {
        // Open UDP socket
        auto sock = net::openudp(addr);

        // TODO: Check if open successful
        return std::make_shared<Client>(sock);
    }
}
