#pragma once

#include "main.h"

#include <utils/latest_value.h>

#include <array>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <future>
#include <memory>
#include <mutex>
#include <optional>
#include <thread>
#include <unordered_map>

class SpotSession {
public:
    static constexpr size_t SourceCount = 4;
    static constexpr size_t MaxCandidates = 128;

    struct SourceState {
        bool listening = false;
        uint64_t run = 0;
        uint64_t visibility = 0;
    };

    struct ViewRange {
        double low;
        double high;
        std::chrono::minutes lifetime;

        bool operator==(const ViewRange& other) const {
            return low == other.low && high == other.high && lifetime == other.lifetime;
        }
    };

    struct Entry {
        Spot spot;
        size_t source;
        uint64_t visibility;
    };

    using View = std::vector<Entry>;
    using Sources = std::array<SourceState, SourceCount>;
    using Factory = std::function<std::unique_ptr<SpotProvider>()>;
    using Factories = std::array<Factory, SourceCount>;

    SpotSession(Factories factories, std::chrono::minutes retention);
    ~SpotSession();

    void setSources(const Sources& sources);
    bool requestView(ViewRange range);
    bool takeView(View& displayed) { return pendingView.tryTake(displayed); }
    void retire();

private:
    struct Incoming {
        Spot spot;
        size_t source;
        uint64_t run;
    };

    struct ProviderSlot {
        std::unique_ptr<SpotProvider> provider;
        std::optional<uint64_t> run;
        bool cancellationRequested = false;
        std::future<void> stopping;
    };

    using Time = std::chrono::system_clock::time_point;

    void run();
    void receive(Spot spot, size_t source, uint64_t run);
    bool updateProviders(const Sources& sources);
    void stopProviders();
    bool merge(std::deque<Incoming>& batch, const Sources& sources, Time now);
    View makeView(const ViewRange& range, Time now) const;

    const Factories factories;
    const std::chrono::minutes retention;
    std::mutex mutex;
    std::condition_variable changed;
    bool retired = false;
    bool controlsChanged = false;
    Sources desired{};
    std::optional<ViewRange> requestedRange;
    std::deque<Incoming> pending;
    LatestValue<View> pendingView;

    // Owned by the collection worker.
    std::array<ProviderSlot, SourceCount> providers;
    std::unordered_map<std::string, Entry> spots;
    std::thread worker;
};
