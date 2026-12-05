#pragma once
#include <utils/net.h>
#include <dsp/stream.h>
#include <dsp/types.h>
#include <utils/source_session.h>
#include <deque>
#include <thread>
#include <vector>
#include <mutex>

#define RFSPACE_MAX_SIZE                8192
// Largest legal message, header included: a data item whose 13-bit length
// field is 0 is 8194 bytes (NetSDR Interface Specification).
#define RFSPACE_MAX_ITEM_SIZE           (RFSPACE_MAX_SIZE + 2)
// UDP receive buffer: the largest possible datagram, so an oversized one is
// read whole and rejected instead of truncated. On Windows a truncated
// datagram is a recvfrom() error, which would close the socket.
#define RFSPACE_UDP_RECV_SIZE           65536
#define RFSPACE_HEARTBEAT_INTERVAL_MS   1000
#define RFSPACE_TIMEOUT_MS              3000

namespace rfspace {
    enum H2TMessageType {
        RFSPACE_MSG_TYPE_H2T_SET_CTRL_ITEM,
        RFSPACE_MSG_TYPE_H2T_REQ_CTRL_ITEM,
        RFSPACE_MSG_TYPE_H2T_REQ_CTRL_ITEM_RANGE,
        RFSPACE_MSG_TYPE_H2T_DATA_ITEM_ACK_REQ,
        RFSPACE_MSG_TYPE_H2T_DATA_ITEM_0,
        RFSPACE_MSG_TYPE_H2T_DATA_ITEM_1,
        RFSPACE_MSG_TYPE_H2T_DATA_ITEM_2,
        RFSPACE_MSG_TYPE_H2T_DATA_ITEM_3,
    };

    enum T2HMessageType {
        RFSPACE_MSG_TYPE_T2H_SET_CTRL_ITEM_RESP,
        RFSPACE_MSG_TYPE_T2H_UNSOL_CTRL_ITEM,
        RFSPACE_MSG_TYPE_T2H_REQ_CTRL_ITEM_RANGE_RESP,
        RFSPACE_MSG_TYPE_T2H_DATA_ITEM_ACK_REQ,
        RFSPACE_MSG_TYPE_T2H_DATA_ITEM_0,
        RFSPACE_MSG_TYPE_T2H_DATA_ITEM_1,
        RFSPACE_MSG_TYPE_T2H_DATA_ITEM_2,
        RFSPACE_MSG_TYPE_T2H_DATA_ITEM_3,
    };

    enum RFPort {
        RFSPACE_RF_PORT_AUTO,
        RFSPACE_RF_PORT_1,
        RFSPACE_RF_PORT_2
    };

    enum SampleFormat {
        RFSPACE_SAMP_FORMAT_REAL    = 0x00,
        RFSPACE_SAMP_FORMAT_COMPLEX = 0x80
    };

    enum State {
        RFSPACE_STATE_IDLE  = 1,
        RFSPACE_STATE_RUN   = 2
    };

    enum SampleDepth {
        RFSPACE_SAMP_FORMAT_16BIT   = 0x00,
        RFSPACE_SAMP_FORMAT_24BIT   = 0x80
    };

    enum DeviceID : uint32_t {
        RFSPACE_DEV_ID_CLOUD_SDR    = 0x44534C43,
        RFSPACE_DEV_ID_CLOUD_IQ     = 0x51494C43,
        RFSPACE_DEV_ID_NET_SDR      = 0x53445204,
        RFSPACE_DEV_ID_SDR_IP       = 0x53445203
    };

    enum ControlItem {
        RFSPACE_CTRL_ITEM_MODEL_NAME    = 0x0001,
        RFSPACE_CTRL_ITEM_SERIAL        = 0x0002,
        RFSPACE_CTRL_ITEM_IFACE_VER     = 0x0003,
        RFSPACE_CTRL_ITEM_VERSION       = 0x0004,
        RFSPACE_CTRL_ITEM_STATUS        = 0x0005,
        RFSPACE_CTRL_ITEM_DEV_NAME      = 0x0008,
        RFSPACE_CTRL_ITEM_PROD_ID       = 0x0009,
        RFSPACE_CTRL_ITEM_OPTIONS       = 0x000A,
        RFSPACE_CTRL_ITEM_SECURE_CODE   = 0x000B,
        RFSPACE_CTRL_ITEM_FPGA_CONF     = 0x000C,
        RFSPACE_CTRL_ITEM_STATE         = 0x0018,
        RFSPACE_CTRL_ITEM_NCO_FREQUENCY = 0x0020,
        RFSPACE_CTRL_ITEM_RF_PORT       = 0x0030,
        RFSPACE_CTRL_ITEM_PORT_RANGE    = 0x0032,
        RFSPACE_CTRL_ITEM_RF_GAIN       = 0x0038,
        RFSPACE_CTRL_ITEM_DOWNCONV_GAIN = 0x003A,
        RFSPACE_CTRL_ITEM_RF_FILTER     = 0x0044,
        RFSPACE_CTRL_ITEM_AD_MODE       = 0x008A,
        RFSPACE_CTRL_ITEM_SAMP_RATE_CAL = 0x00B0,
        RFSPACE_CTRL_ITEM_TRIG_FREQ     = 0x00B2,
        RFSPACE_CTRL_ITEM_TRIG_PHASE    = 0x00B3,
        RFSPACE_CTRL_ITEM_SYNC_MODE     = 0x00B4,
        RFSPACE_CTRL_ITEM_IQ_SAMP_RATE  = 0x00B8,
        RFSPACE_CTRL_ITEM_UDP_PKT_SIZE  = 0x00C4,
        RFSPACE_CTRL_ITEM_UDP_ADDR      = 0x00C5,
        RFSPACE_CTRL_ITEM_TX_STATE      = 0x0118,
        RFSPACE_CTRL_ITEM_TX_FREQUENCY  = 0x0120,
        RFSPACE_CTRL_ITEM_TX_SAMP_RATE  = 0x01B8,
        RFSPACE_CTRL_ITEM_SERIAL_OPEN   = 0x0200,
        RFSPACE_CTRL_ITEM_SERIAL_CLOSE  = 0x0201,
        RFSPACE_CTRL_ITEM_SER_BOOT_RATE = 0x0202,
        RFSPACE_CTRL_ITEM_AUX_SIG_MODE  = 0x0280,
        RFSPACE_CTRL_ITEM_ERROR_LOG     = 0x0410
    };

    class Client {
    public:
        using Stream = dsp::stream<dsp::complex_t>;
        using Session = SourceSession<Client>;

        static std::unique_ptr<Session> openSession(std::string host, uint16_t port, std::shared_ptr<Stream> output);
        ~Client();

        DeviceID deviceId() const { return m_deviceId; }
        std::vector<uint32_t> getSamplerates() const;
        const char* failureReason() const { return m_error.load(); }
        bool receivedIq(uint64_t run) const { return run != 0 && m_receivedIqRun.load() == run; }

        void setFrequency(double freq);
        void setPort(RFPort port);
        void setGain(int8_t gain);
        void setSampleRate(uint32_t sampleRate);
        uint64_t start();
        void stop();

    private:
        struct Command {
            ControlItem item;
            uint64_t value;
            uint64_t run = 0;
        };

        Client(std::shared_ptr<net::Socket> tcp, std::shared_ptr<net::Socket> udp, Stream& output,
               const std::atomic<bool>& cancelled, DeviceID deviceId);

        void enqueue(ControlItem item, uint64_t value);
        void enqueueLocked(Command command);
        void runControl();
        void runIq();
        bool closing() const;
        uint64_t receiveRun(uint64_t previous);
        void fail(const char* reason);

        const std::shared_ptr<net::Socket> m_tcp;
        const std::shared_ptr<net::Socket> m_udp;
        Stream& m_output;
        const std::atomic<bool>& m_cancelled;
        const DeviceID m_deviceId;
        std::atomic<bool> m_closing{false};
        std::atomic<const char*> m_error{nullptr};
        std::atomic<int> m_blockSize;
        std::atomic<uint64_t> m_receivedIqRun{0};

        // Neither worker holds this lock during socket I/O or stream swaps.
        std::mutex m_mutex;
        std::deque<Command> m_commands;
        uint64_t m_nextRun = 0;
        uint64_t m_requestedRun = 0;
        uint64_t m_activeRun = 0;
        std::thread m_controlWorker;
        std::thread m_iqWorker;
    };
}
