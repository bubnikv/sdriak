#include <signal_path/signal_path.h>
#include <atomic>

namespace sigpath {
    TuningModel tuningModel;
    IQFrontEnd iqFrontEnd;
    VFOManager vfoManager;
    SourceManager sourceManager;
    SinkManager sinkManager;
    Event<bool> txState;

    namespace {
        std::atomic<bool> transmitActive{false};
    }

    void setTransmitActive(bool active) {
        if (transmitActive.exchange(active, std::memory_order_relaxed) != active) {
            txState.emit(active);
        }
    }

    bool isTransmitting() {
        return transmitActive.load(std::memory_order_relaxed);
    }
};
