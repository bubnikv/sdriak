#include <gui/app_suspension.h>

#include <algorithm>

namespace gui {
    namespace {
        bool suspendedNow = false;
    }

    bool appSuspended() { return suspendedNow; }

    Event<bool>& onAppSuspended() {
        static Event<bool> event;
        return event;
    }

    void setAppSuspended(bool suspended) {
        if (suspendedNow == suspended) { return; }
        suspendedNow = suspended;
        onAppSuspended().emit(suspended);
    }
}
