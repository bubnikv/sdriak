#pragma once

#include <algorithm>
#include <memory>
#include <new>
#include <vector>

namespace ImGui {
    // Newest-first FFT history. The caller serializes access, including writes
    // through append() and overwriteNewest(). Pixel rows use the same slots.
    class WaterfallHistory {
    public:
        void resize(int height) {
            if (height == capacity()) { return; }
            std::vector<std::unique_ptr<float[]>> resized(height);
            const int retained = std::min(count, height);
            for (int age = 0; age < retained; ++age) {
                resized[age] = std::move(rows[slot(age)]);
            }
            rows.swap(resized);
            newest = 0;
            count = retained;
        }

        void clear() { count = 0; }

        void releaseRows() {
            clear();
            for (auto& row : rows) { row.reset(); }
        }

        int size() const { return count; }
        int slot(int age) const { return (newest + age) % capacity(); }
        const float* row(int age) const { return rows[slot(age)].get(); }
        const float* latest() const { return count ? row(0) : nullptr; }

        float* append(int bins) {
            const int next = (newest + capacity() - 1) % capacity();
            auto& row = rows[next];
            if (!row) {
                row.reset(new (std::nothrow) float[bins]);
                if (!row) { return nullptr; }
            }
            newest = next;
            count = std::min(count + 1, capacity());
            return row.get();
        }

        float* overwriteNewest(int bins) {
            return count ? rows[newest].get() : append(bins);
        }

    private:
        int capacity() const { return static_cast<int>(rows.size()); }

        std::vector<std::unique_ptr<float[]>> rows{1};
        int newest = 0;
        int count = 0;
    };
}
