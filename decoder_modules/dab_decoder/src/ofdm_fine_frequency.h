#pragma once

#include <atomic>
#include <cmath>
#include <cstdint>
#include <mutex>
#include <optional>

namespace dab {
    class FineFrequencyOffset {
    public:
        float get() const { return m_offset.load(std::memory_order_relaxed); }

        uint64_t generation() const {
            std::lock_guard<std::mutex> lock(m_mutex);
            return m_generation;
        }

        void reset() {
            std::lock_guard<std::mutex> lock(m_mutex);
            ++m_generation;
            m_offset.store(0.0f, std::memory_order_relaxed);
        }

        // The IQ thread can adjust the offset directly. Coordinator updates
        // carry the generation of the frame that produced the correction.
        void adjust(float delta, float wrap, std::optional<uint64_t> frameGeneration = std::nullopt) {
            std::lock_guard<std::mutex> lock(m_mutex);
            if (frameGeneration && *frameGeneration != m_generation) { return; }
            const float offset = m_offset.load(std::memory_order_relaxed);
            m_offset.store(std::fmod(offset + delta, wrap), std::memory_order_relaxed);
        }

    private:
        std::atomic<float> m_offset{0.0f};
        mutable std::mutex m_mutex;
        uint64_t m_generation = 0;
    };
}
