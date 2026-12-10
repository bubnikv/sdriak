#pragma once

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <iterator>
#include <limits>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <vector>

namespace gui {
    // Append-only CPU storage. A producer fills its batch in place and
    // publishes it at release(). The renderer stages a bounded slice and
    // skips a frame if the producer holds the lock.
    class LineImageRows {
    public:
        struct Progress {
            // GCC 9 instantiates the atomic's default constructor before LineImageRows is complete.
            constexpr Progress(uint32_t generation = 0, int rows = 0) noexcept
                : generation(generation), rows(rows) {}

            uint32_t generation;
            int rows;
        };

        LineImageRows(int width, int chunkRows)
            : stride(bytesPerRow(width)), chunkRows(std::max(1, chunkRows)) {}

        Progress progress() const { return published.load(); }
        size_t rowBytes() const { return stride; }

        uint8_t* acquire(int count) {
            std::unique_lock lock(mutex);
            auto latest = progress();
            if (latest.generation != writing.generation) {
                chunks.clear();
                writing = latest;
            }
            if (count <= 0 || count > std::numeric_limits<int>::max() - writing.rows) {
                throw std::invalid_argument("Invalid number of image rows");
            }

            if (chunks.empty() || count > chunks.back().capacity - (writing.rows - chunks.back().first)) {
                const int rows = std::max(count, chunkRows);
                if (size_t(rows) > std::numeric_limits<size_t>::max() / stride) {
                    throw std::length_error("Image row storage exceeds the address space");
                }
                chunks.push_back({writing.rows, rows, std::unique_ptr<uint8_t[]>(new uint8_t[stride * rows])});
            }
            auto& chunk = chunks.back();
            uint8_t* destination = chunk.data.get() + stride * (writing.rows - chunk.first);
            reserved = count;
            lock.release();
            return destination;
        }

        void release() {
            std::lock_guard lock(mutex, std::adopt_lock);
            auto previous = writing;
            writing.rows += reserved;
            // A clear during a producer batch wins over this publication.
            published.compare_exchange_strong(previous, writing);
        }

        void clear() {
            auto previous = progress();
            while (!published.compare_exchange_weak(previous, {previous.generation + 1, 0})) {}
        }

        int tryCopy(Progress view, int first, int count, uint8_t* destination) {
            if (first < 0 || first >= view.rows || count <= 0) { return 0; }
            std::unique_lock lock(mutex, std::try_to_lock);
            if (!lock || first >= writing.rows || view.generation != writing.generation ||
                view.generation != progress().generation) { return 0; }

            auto end = std::upper_bound(chunks.begin(), chunks.end(), first,
                                        [](int line, const Chunk& chunk) { return line < chunk.first; });
            const auto& chunk = *std::prev(end);
            const int next = end == chunks.end() ? std::min(view.rows, writing.rows) : std::min(view.rows, end->first);
            const int copied = std::min(count, next - first);
            std::memcpy(destination, chunk.data.get() + stride * (first - chunk.first), stride * copied);
            return copied;
        }

    private:
        static size_t bytesPerRow(int width) {
            if (width <= 0 || size_t(width) > std::numeric_limits<size_t>::max() / 4) {
                throw std::invalid_argument("Invalid image width");
            }
            return size_t(width) * 4;
        }

        struct Chunk {
            int first;
            int capacity;
            std::unique_ptr<uint8_t[]> data;
        };

        const size_t stride;
        const int chunkRows;
        std::atomic<Progress> published{Progress{}};
        std::mutex mutex;
        std::vector<Chunk> chunks;
        Progress writing;
        int reserved = 0;
    };
}
