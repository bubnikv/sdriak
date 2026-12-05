#include "spot_session.h"

#include <utils/flog.h>

#include <algorithm>
#include <cmath>

using namespace std::chrono_literals;

namespace {
    constexpr size_t MaxPending = 4096;
    constexpr size_t MaxRetained = 8192;

    void limitText(std::string& text, size_t maxBytes) {
        if (text.size() <= maxBytes) { return; }
        // Keep the cut at a UTF-8 character boundary.
        while (maxBytes > 0 && (static_cast<unsigned char>(text[maxBytes]) & 0xc0) == 0x80) {
            --maxBytes;
        }
        text = text.substr(0, maxBytes);
    }
}

SpotSession::SpotSession(Factories factories, std::chrono::minutes retention)
    : factories(std::move(factories)), retention(retention), worker(&SpotSession::run, this) {}

SpotSession::~SpotSession() {
    retire();
    worker.join();
}

void SpotSession::setSources(const Sources& sources) {
    {
        std::lock_guard lock(mutex);
        desired = sources;
        controlsChanged = true;
    }
    changed.notify_one();
}

bool SpotSession::requestView(ViewRange range) {
    {
        std::unique_lock lock(mutex, std::try_to_lock);
        if (!lock) { return false; }
        requestedRange = range;
        controlsChanged = true;
    }
    changed.notify_one();
    return true;
}

void SpotSession::retire() {
    {
        std::lock_guard lock(mutex);
        retired = true;
    }
    changed.notify_one();
}

void SpotSession::receive(Spot spot, size_t source, uint64_t run) {
    if (!std::isfinite(spot.frequency) || spot.label.empty()) { return; }
    limitText(spot.label, 64);
    limitText(spot.spotter, 128);
    limitText(spot.location, 256);
    limitText(spot.comment, 256);
    std::optional<Incoming> discarded;
    bool wake;
    {
        std::lock_guard lock(mutex);
        if (retired || !desired[source].listening || desired[source].run != run) { return; }
        wake = pending.empty();
        if (pending.size() == MaxPending) {
            discarded.emplace(std::move(pending.front()));
            pending.pop_front();
        }
        pending.push_back({std::move(spot), source, run});
    }
    if (wake) { changed.notify_one(); }
}

bool SpotSession::updateProviders(const Sources& sources) {
    bool waitingForStops = false;
    for (size_t i = 0; i < providers.size(); ++i) {
        auto& slot = providers[i];
        const auto& source = sources[i];
        if (slot.stopping.valid()) {
            if (slot.stopping.wait_for(0ms) != std::future_status::ready) {
                waitingForStops = true;
                continue;
            }
            slot.stopping.get();
            slot.provider.reset();
            slot.cancellationRequested = false;
        }
        if (slot.provider) {
            if (source.listening && slot.run == source.run) { continue; }
            const bool firstAttempt = !slot.cancellationRequested;
            if (firstAttempt) {
                slot.provider->requestStop();
                slot.cancellationRequested = true;
            }
            // The slot owns the provider until its stop has finished. Only
            // this slot waits to start a replacement.
            try {
                slot.stopping = std::async(std::launch::async, [provider = slot.provider.get()] {
                    provider->stop();
                });
            }
            catch (const std::exception& e) {
                if (firstAttempt) { flog::warn("Spots provider {} stop will be retried: {}", i, e.what()); }
            }
            waitingForStops = true;
            continue;
        }
        if (!source.listening || slot.run == source.run) { continue; }
        {
            std::lock_guard lock(mutex);
            if (retired || !desired[i].listening || desired[i].run != source.run) { continue; }
        }
        // Try once per activation. An explicit restart can retry a failed start.
        slot.run = source.run;
        try {
            auto provider = factories[i]();
            provider->registerAddSpot([this, i, run = source.run](Spot spot) { receive(std::move(spot), i, run); });
            provider->start();
            slot.provider = std::move(provider);
        }
        catch (const std::exception& e) {
            flog::error("Spots provider {} failed to start: {}", i, e.what());
        }
    }
    return waitingForStops;
}

void SpotSession::stopProviders() {
    // The session has retired. Cancel all remaining transports before waiting
    // for any of them so the reaper can drain the session in parallel.
    for (auto& slot : providers) {
        if (slot.provider && !slot.cancellationRequested) { slot.provider->requestStop(); }
    }
    for (auto& slot : providers) {
        if (slot.stopping.valid()) { slot.stopping.get(); }
        else if (slot.provider) { slot.provider->stop(); }
        slot.provider.reset();
    }
}

bool SpotSession::merge(std::deque<Incoming>& batch, const Sources& sources, Time now) {
    bool updated = false;
    const auto oldest = now - retention;
    for (auto it = spots.begin(); it != spots.end();) {
        const Entry& entry = it->second;
        if (entry.spot.spotTime < oldest || entry.visibility != sources[entry.source].visibility) {
            it = spots.erase(it);
            updated = true;
        } else { ++it; }
    }

    for (auto& incoming : batch) {
        const auto& source = sources[incoming.source];
        if (!source.listening || source.run != incoming.run || incoming.spot.spotTime < oldest) { continue; }
        auto existing = spots.find(incoming.spot.label);
        if (existing != spots.end() && existing->second.spot.spotTime >= incoming.spot.spotTime) { continue; }
        std::string label = incoming.spot.label;
        spots.insert_or_assign(std::move(label), Entry{std::move(incoming.spot), incoming.source, source.visibility});
        updated = true;
    }
    if (spots.size() > MaxRetained) {
        std::vector<const Entry*> byTime;
        byTime.reserve(spots.size());
        for (const auto& item : spots) { byTime.push_back(&item.second); }
        const size_t excess = byTime.size() - MaxRetained;
        std::nth_element(byTime.begin(), byTime.begin() + excess, byTime.end(), [](const Entry* a, const Entry* b) {
            if (a->spot.spotTime != b->spot.spotTime) { return a->spot.spotTime < b->spot.spotTime; }
            return a->spot.label < b->spot.label;
        });
        for (size_t i = 0; i < excess; ++i) {
            // Erase through an iterator so the key is not borrowed during erase.
            spots.erase(spots.find(byTime[i]->spot.label));
        }
    }
    return updated;
}

SpotSession::View SpotSession::makeView(const ViewRange& range, Time now) const {
    std::vector<const Entry*> ordered;
    const auto oldest = now - range.lifetime;
    for (const auto& item : spots) {
        const auto& entry = item.second;
        if (entry.spot.frequency >= range.low && entry.spot.frequency <= range.high && entry.spot.spotTime >= oldest) {
            ordered.push_back(&entry);
        }
    }
    std::sort(ordered.begin(), ordered.end(), [](const Entry* a, const Entry* b) {
        if (a->spot.frequency != b->spot.frequency) { return a->spot.frequency < b->spot.frequency; }
        if (a->spot.spotTime != b->spot.spotTime) { return a->spot.spotTime > b->spot.spotTime; }
        return a->spot.label < b->spot.label;
    });
    View result;
    const size_t count = std::min(ordered.size(), MaxCandidates);
    result.reserve(count);
    for (size_t i = 0; i < count; ++i) {
        // Spread dense samples across the frequency-sorted view.
        const size_t index = ordered.size() <= MaxCandidates ? i : i * (ordered.size() - 1) / (MaxCandidates - 1);
        result.push_back(*ordered[index]);
    }
    return result;
}

void SpotSession::run() {
    using Clock = std::chrono::steady_clock;
    auto nextBatch = Clock::now();
    std::optional<Time> oldestDisplayed;
    bool waitingForStops = false;
    for (;;) {
        std::deque<Incoming> batch;
        std::optional<ViewRange> range;
        Sources sources;
        bool applyControls;
        {
            std::unique_lock lock(mutex);
            changed.wait_for(lock, waitingForStops ? 50ms : 1s, [this] {
                return retired || controlsChanged || !pending.empty();
            });
            if (!pending.empty()) {
                changed.wait_until(lock, nextBatch, [this] { return retired || controlsChanged; });
            }
            if (retired) { break; }
            pending.swap(batch);
            range = requestedRange;
            sources = desired;
            applyControls = std::exchange(controlsChanged, false);
        }

        waitingForStops = updateProviders(sources);

        auto now = std::chrono::system_clock::now();
        const bool updated = merge(batch, sources, now);
        if (range && (updated || applyControls || (oldestDisplayed && *oldestDisplayed < now - range->lifetime))) {
            auto view = makeView(*range, now);
            oldestDisplayed.reset();
            for (const auto& entry : view) {
                if (!oldestDisplayed || entry.spot.spotTime < *oldestDisplayed) {
                    oldestDisplayed = entry.spot.spotTime;
                }
            }
            pendingView.publish(std::move(view));
        }
        nextBatch = Clock::now() + 50ms;
    }
    stopProviders();
}
