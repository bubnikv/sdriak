// The receive path as one piece: IQ goes through IQFrontEnd into two receivers
// made by VFOManager, as in the application but without a window. Every sample
// put in must come out once, at the right frequency and level.
#include "test_support.h"

#include <gui/gui.h>
#include <signal_path/signal_path.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <complex>
#include <condition_variable>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace {
    using namespace std::chrono_literals;

    constexpr double kPi = 3.14159265358979323846;
    constexpr int kFftSize = 1024;
    constexpr double kAudioRate = 48000.0;
    constexpr double kBandwidth = 12500.0;
    constexpr float kLevel = 0.4f;
    // Output samples that may still carry the filters' transient.
    constexpr size_t kSettle = 2000;

    void require(bool ok, const std::string& what) {
        if (!ok) { throw std::runtime_error(what); }
    }

    // Two carriers of equal level. The phases run on across blocks and rate
    // changes, so a lost, repeated or swapped block shows as a phase jump.
    struct Source {
        dsp::stream<dsp::complex_t> out;
        double rate = 0.0;
        double carriers[2] = {};

        void send(int count) {
            for (int i = 0; i < count; i++) {
                std::complex<double> sum = 0.0;
                for (int c = 0; c < 2; c++) {
                    sum += std::polar((double)kLevel, m_phases[c]);
                    m_phases[c] = std::remainder(m_phases[c] + 2.0 * kPi * carriers[c] / rate, 2.0 * kPi);
                }
                out.writeBuf[i] = { (float)sum.real(), (float)sum.imag() };
            }
            require(out.swap(count), "the front end stopped reading");
        }

    private:
        double m_phases[2] = {};
    };

    // One receiver and the thread that collects its output.
    class Receiver {
    public:
        Receiver(const std::string& name, double offset)
            : m_vfo(sigpath::vfoManager.createVFO(name, ImGui::WaterfallVFO::REF_CENTER, offset, kBandwidth,
                                                  kAudioRate, kBandwidth, kBandwidth, true)) {
            require(m_vfo != nullptr, "could not create receiver " + name);
            m_reader = std::thread([this] {
                for (int count; (count = m_vfo->output->read()) >= 0;) {
                    {
                        std::lock_guard lock(m_mutex);
                        const auto* data = m_vfo->output->readBuf;
                        m_samples.insert(m_samples.end(), data, data + count);
                    }
                    m_vfo->output->flush();
                    m_changed.notify_all();
                }
            });
        }

        ~Receiver() {
            m_vfo->output->stopReader();
            m_reader.join();
            m_vfo->output->clearReadStop();
            sigpath::vfoManager.deleteVFO(m_vfo);
        }

        void setOffset(double offset) { m_vfo->setOffset(offset); }

        bool waitFor(size_t count) {
            std::unique_lock lock(m_mutex);
            return m_changed.wait_for(lock, 10s, [&] { return m_samples.size() >= count; });
        }

        std::vector<dsp::complex_t> take() {
            std::lock_guard lock(m_mutex);
            return std::exchange(m_samples, {});
        }

    private:
        VFOManager::VFO* m_vfo;
        std::mutex m_mutex;
        std::condition_variable m_changed;
        std::vector<dsp::complex_t> m_samples;
        std::thread m_reader;
    };

    // The last finished FFT line.
    struct Spectrum {
        std::mutex mutex;
        std::vector<float> line = std::vector<float>(kFftSize);
        std::vector<float> last;
        int lines = 0;

        static float* acquire(void* ctx) { return static_cast<Spectrum*>(ctx)->line.data(); }
        static void release(void* ctx) {
            auto& self = *static_cast<Spectrum*>(ctx);
            std::lock_guard lock(self.mutex);
            self.last = self.line;
            self.lines++;
        }
    };

    // A clean carrier at `frequency`: every sample one phase step after the one
    // before, at a steady level. The filters' passband is only flat to about
    // half a dB, so the level itself is held to 1 dB.
    void checkCarrier(const std::vector<dsp::complex_t>& samples, double frequency, const std::string& what) {
        const double step = 2.0 * kPi * frequency / kAudioRate;
        double worstStep = 0.0, lowest = 1e9, highest = 0.0;
        for (size_t i = kSettle; i < samples.size(); i++) {
            const std::complex<double> now(samples[i].re, samples[i].im), before(samples[i - 1].re, samples[i - 1].im);
            // std::min and std::max below would skip a NaN.
            require(std::isfinite(now.real()) && std::isfinite(now.imag()), what + ": invalid sample " + std::to_string(i));
            worstStep = std::max(worstStep, std::fabs(std::arg(now * std::conj(before) * std::polar(1.0, -step))));
            lowest = std::min(lowest, std::abs(now));
            highest = std::max(highest, std::abs(now));
        }
        require(worstStep < 0.0005, what + ": phase off by up to " + std::to_string(worstStep) + " rad between samples");
        require(highest < 1.005 * lowest, what + ": level between " + std::to_string(lowest) + " and " + std::to_string(highest));
        require(std::fabs(20.0 * std::log10(highest / kLevel)) < 1.0, what + ": level " + std::to_string(highest) +
                " instead of " + std::to_string(kLevel));
    }

    struct Path {
        Source source;
        Spectrum spectrum;
        IQFrontEnd& frontEnd = sigpath::iqFrontEnd;

        explicit Path(double rate) {
            source.rate = rate;
            frontEnd.init(&source.out, rate, false, 1, false, kFftSize, 50.0, IQFrontEnd::NUTTALL,
                          Spectrum::acquire, Spectrum::release, &spectrum);
            frontEnd.start();
        }
        ~Path() { frontEnd.stop(); }

        // Sends half a second and checks what each receiver got: the carrier
        // `tones` Hz from its centre, and exactly as many samples as were sent.
        void run(Receiver* const (&receivers)[2], const double (&tones)[2], const std::string& what) {
            const int block = (int)(source.rate / 100.0);
            const double ratio = kAudioRate / source.rate;
            for (int sent = 1; sent <= 50; sent++) {
                source.send(block);
                // At most 8 blocks under way: the input ring holds 32 and
                // loses all of them when it is overrun.
                const double due = (sent - 8) * block * ratio - 1.0;
                for (auto* receiver : receivers) {
                    require(due <= 0.0 || receiver->waitFor((size_t)due), what + ": samples got lost");
                }
            }
            const size_t expected = (size_t)std::lround(50 * block * ratio);
            for (int i = 0; i < 2; i++) {
                const std::string name = what + ", receiver " + std::to_string(i + 1);
                require(receivers[i]->waitFor(expected - 1), name + ": samples got lost");
                const auto samples = receivers[i]->take();
                require(samples.size() <= expected + 1, name + ": " + std::to_string(samples.size()) +
                        " samples instead of " + std::to_string(expected));
                checkCarrier(samples, tones[i], name);
            }
        }
    };

    void receivePath() {
        constexpr double kOffsets[2] = { 30000.0, -50000.0 };
        constexpr double kTones[2] = { 1000.0, -2000.0 };

        Path path(240000.0);
        for (int i = 0; i < 2; i++) { path.source.carriers[i] = kOffsets[i] + kTones[i]; }
        Receiver first("first", kOffsets[0]), second("second", kOffsets[1]);
        Receiver* const receivers[2] = { &first, &second };

        path.run(receivers, kTones, "steady signal");

        // The waterfall gets the same IQ: both carriers stand in their bins.
        {
            std::lock_guard lock(path.spectrum.mutex);
            require(path.spectrum.lines > 0, "no spectrum line was made");
            const auto& line = path.spectrum.last;
            for (double carrier : path.source.carriers) {
                const int bin = kFftSize / 2 + (int)std::lround(carrier / path.source.rate * kFftSize);
                const auto from = line.begin() + bin - 20, to = line.begin() + bin + 21;
                const int peak = (int)(std::max_element(from, to) - line.begin());
                require(std::abs(peak - bin) <= 1 && line[peak] > line[bin + 20] + 60.0f,
                        "spectrum: carrier at bin " + std::to_string(peak) + " instead of " + std::to_string(bin));
            }
        }

        // Tuning one receiver moves its carrier and leaves the other alone.
        first.setOffset(kOffsets[0] + 2500.0);
        path.run(receivers, { kTones[0] - 2500.0, kTones[1] }, "after tuning a receiver");
        first.setOffset(kOffsets[0]);

        for (int i = 1; i <= 3; i++) {
            path.frontEnd.stop();
            path.frontEnd.start();
            path.run(receivers, kTones, "restart " + std::to_string(i));
        }

        path.frontEnd.stop();
        path.frontEnd.setBuffering(true);
        path.frontEnd.start();
        path.run(receivers, kTones, "with the input ring");

        for (double rate : { 192000.0, 250000.0 }) {
            path.frontEnd.setSampleRate(rate, true);
            path.source.rate = rate;
            path.run(receivers, kTones, "at " + std::to_string((int)rate) + " S/s");
        }
    }
}

int main() { return test_support::run("receive_path_tests", receivePath); }
