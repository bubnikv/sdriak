#include <m17dsp.h>

#include <algorithm>
#include <cstdlib>
#include <iostream>
#include <thread>

namespace {
    void check(bool condition, const char* message) {
        if (!condition) {
            std::cerr << message << '\n';
            std::exit(1);
        }
    }

    void sendFrame(dsp::stream<uint8_t>& input, dsp::M17Codec2Decode& decoder, uint16_t frame) {
        constexpr int bytes = 2 + 2 * 8;
        std::fill_n(input.writeBuf, bytes, 0);
        input.writeBuf[0] = static_cast<uint8_t>(frame >> 8);
        input.writeBuf[1] = static_cast<uint8_t>(frame);
        check(input.swap(bytes) && decoder.run() == bytes, "The decoder rejected the fixture frame");
    }

    void consumeAudio(dsp::M17Codec2Decode& decoder) {
        check(decoder.out.read() > 0, "A received frame did not produce audio");
        decoder.out.flush();
    }
}

int main() {
    dsp::stream<uint8_t> input;
    dsp::M17Codec2Decode decoder(&input);
    check(!decoder.isReceiving(), "Reception was active before any frame");

    sendFrame(input, decoder, 12);
    check(!decoder.isReceiving(), "An isolated frame started reception");
    sendFrame(input, decoder, 13);
    check(decoder.isReceiving(), "Consecutive frames did not start reception");
    consumeAudio(decoder);

    std::this_thread::sleep_for(std::chrono::milliseconds(M17_STREAM_TIMEOUT + 10));
    check(!decoder.isReceiving(), "The last reception remained active after its deadline");
    sendFrame(input, decoder, 14);
    check(decoder.isReceiving(), "A consecutive frame failed to refresh the deadline");
    consumeAudio(decoder);

    decoder.resetReception();
    check(!decoder.isReceiving(), "The published reception survived reset");
    sendFrame(input, decoder, 15);
    check(!decoder.isReceiving(), "A new session used the previous frame number");
    return 0;
}
