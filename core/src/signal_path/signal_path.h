#pragma once
#include "iq_frontend.h"
#include "vfo_manager.h"
#include "source.h"
#include "sink.h"
#include "tuning_model.h"
#include <module.h>
#include <utils/event.h>

namespace sigpath {
    SDRPP_EXPORT TuningModel tuningModel;
    SDRPP_EXPORT IQFrontEnd iqFrontEnd;
    SDRPP_EXPORT VFOManager vfoManager;
    SDRPP_EXPORT SourceManager sourceManager;
    SDRPP_EXPORT SinkManager sinkManager;
    SDRPP_EXPORT Event<bool> txState;

    // The active source publishes TX status. DSP blocks sample it directly.
    void setTransmitActive(bool active);
    bool isTransmitting();
};
