#pragma once

#include <utils/event.h>

namespace gui {
    // Whether the user has left the app on Android: from the activity's pause
    // to its resume. Not the dark sleep phase, in which playback goes on, and
    // never on the desktop. App thread only.
    bool appSuspended();

    // True when the app is suspended, false when it resumes. Playback has
    // stopped before; it restarts by itself. The process may end without a
    // resume. A handler must not call ImGui or GL.
    Event<bool>& onAppSuspended();

    // Called by the backend. Announces changes only.
    void setAppSuspended(bool suspended);
}
