#include <core.h>
#include <discord_rpc.h>
#include <gui/gui.h>
#include <module.h>
#include <radio_interface.h>
#include <utils/session_worker.h>

#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <ctime>
#include <future>
#include <memory>
#include <mutex>
#include <optional>

SDRPP_MOD_INFO{
    /* Name:            */ "discord_integration",
    /* Description:     */ "Discord Rich Presence module for SDRIAK",
    /* Author:          */ "Cam K.;Ryzerth",
    /* Version:         */ 0, 0, 2,
    /* Max instances    */ 1
};

namespace {
    using Clock = std::chrono::steady_clock;
    using namespace std::chrono_literals;

    struct PresenceSnapshot {
        double frequency;
        std::string vfo;
        int mode = -1;
    };

    class PresenceSession {
    public:
        void publish(PresenceSnapshot snapshot) {
            std::unique_lock lock(mutex, std::try_to_lock);
            if (lock) { latest = std::move(snapshot); }
        }

        void cancel() {
            {
                std::lock_guard lock(mutex);
                cancelled = true;
            }
            wake.notify_one();
        }

        void run() {
            {
                std::lock_guard lock(mutex);
                if (cancelled) { return; }
            }

            DiscordEventHandlers handlers{};
            Discord_Initialize("834590435708108860", &handlers, 1, "");
            struct Shutdown {
                ~Shutdown() { Discord_Shutdown(); }
            } shutdown;

            DiscordRichPresence presence{};
            presence.details = "Initializing rich presence...";
            presence.startTimestamp = std::time(nullptr);
            presence.largeImageKey = "sdriak_large";
            presence.smallImageKey = "github";
            presence.smallImageText = "SDRIAK on GitHub";
            Discord_UpdatePresence(&presence);

            auto nextUpdate = Clock::now();
            std::optional<PresenceSnapshot> sent;
            bool pumped = false;

            for (;;) {
                std::optional<PresenceSnapshot> snapshot;
                {
                    std::lock_guard lock(mutex);
                    if (cancelled) { break; }
                    if (Clock::now() >= nextUpdate) { snapshot.swap(latest); }
                }
                if (snapshot && (!sent || sent->frequency != snapshot->frequency || sent->mode != snapshot->mode)) {
                    updatePresence(presence, *snapshot);
                    sent = std::move(snapshot);
                    nextUpdate = Clock::now() + 10s;
                }

                Discord_UpdateConnection();
                pumped = true;

                std::unique_lock lock(mutex);
                if (wake.wait_for(lock, 250ms, [this] { return cancelled; })) { break; }
            }

            Discord_ClearPresence();
            if (pumped) { Discord_UpdateConnection(); }
        }

    private:
        static void updatePresence(DiscordRichPresence presence, const PresenceSnapshot& snapshot) {
            const double frequency = snapshot.frequency;
            const char* mode = radioModeValid(snapshot.mode) ? radioModeName(snapshot.mode) : "Raw";
            char label[128];
            if (frequency >= 1000000.0) {
                std::snprintf(label, sizeof label, "%.3fMHz %s", frequency / 1000000.0, mode);
            } else if (frequency >= 1000.0) {
                std::snprintf(label, sizeof label, "%.3fKHz %s", frequency / 1000.0, mode);
            } else {
                std::snprintf(label, sizeof label, "%.3fHz %s", frequency, mode);
            }
            presence.details = "Listening to";
            presence.state = label;
            Discord_UpdatePresence(&presence);
        }

        std::mutex mutex;
        std::condition_variable wake;
        std::optional<PresenceSnapshot> latest;
        bool cancelled = false;
    };

    SessionWorker& presenceWorker() {
        static auto* const worker = new SessionWorker;
        return *worker;
    }

    // Only the app thread uses this handle. The worker owns each session
    // until its IPC calls return, including during instance replacement.
    std::weak_ptr<PresenceSession> activeSession;
}

class DiscordIntegrationModule : public ModuleManager::Instance {
public:
    ~DiscordIntegrationModule() override {
        if (attached) { gui::mainWindow.onFrameDraw.unbindHandler(&frameHandler); }
        disable();
    }

    void postInit() override {
        if (attached || core::args["server"].b()) { return; }
        gui::mainWindow.onFrameDraw.bindHandler(&frameHandler);
        attached = true;
        if (enabled) { enable(); }
    }

    void enable() override {
        enabled = true;
        if (!attached || session) { return; }
        session = std::make_shared<PresenceSession>();
        activeSession = session;
        nextSample = {};
        presenceWorker().submit([lease = session] {
            try { lease->run(); }
            catch (const std::exception& e) { flog::warn("Discord presence worker: {}", e.what()); }
            catch (...) { flog::warn("Discord presence worker failed"); }
        });
    }

    void disable() override {
        enabled = false;
        if (!session) { return; }
        session->cancel();
        session.reset();
    }

    bool isEnabled() override {
        return enabled;
    }

private:
    void sample() {
        if (!session) { return; }
        const auto now = Clock::now();
        if (now < nextSample) { return; }
        nextSample = now + 250ms;

        PresenceSnapshot snapshot{static_cast<double>(gui::freqSelect.frequency), gui::waterfall.selectedVFO};
        if (!snapshot.vfo.empty()) {
            const auto result = core::modComManager.tryCallInterface(snapshot.vfo, "radio",
                                                                     RADIO_IFACE_CMD_GET_MODE, nullptr, &snapshot.mode);
            if (result == ModuleComManager::TryCall::Busy) { return; }
        }
        session->publish(std::move(snapshot));
    }

    bool enabled = true;
    bool attached = false;
    Clock::time_point nextSample{};
    std::shared_ptr<PresenceSession> session;
    EventHandler<MainWindow::FrameDrawArgs> frameHandler{
        [](MainWindow::FrameDrawArgs, void* ctx) { static_cast<DiscordIntegrationModule*>(ctx)->sample(); }, this
    };
};

MOD_EXPORT void _INIT_() {}

MOD_EXPORT ModuleManager::Instance* _CREATE_INSTANCE_(std::string) {
    return new DiscordIntegrationModule;
}

MOD_EXPORT void _DELETE_INSTANCE_(void* instance) {
    delete static_cast<DiscordIntegrationModule*>(instance);
}

MOD_EXPORT void _END_() {
    if (auto session = activeSession.lock()) { session->cancel(); }
    // The app loop is over. Fence worker shutdown before the SDK's globals
    // can be destroyed. A superseded waiting session has already been cancelled.
    auto done = std::make_shared<std::promise<void>>();
    auto completed = done->get_future();
    presenceWorker().submit([done] { done->set_value(); });
    completed.wait();
}
