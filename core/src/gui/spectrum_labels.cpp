#include <gui/spectrum_labels.h>

#include <algorithm>
#include <cmath>

namespace gui {
    namespace {
        constexpr float kPadding = 5.0f; // left and right of the text
        constexpr float kGap = 2.0f;     // between labels and between rows

        struct Interval {
            float left, right;
        };
        using Row = std::vector<Interval>;

        // The vertical extent of a row, and whether two of them meet.
        struct Band {
            float top, bottom;
        };
        bool meet(const Band& a, const Band& b) { return a.top < b.bottom + kGap && b.top < a.bottom + kGap; }

        bool isFree(const Row& row, float left, float right) {
            return std::none_of(row.begin(), row.end(), [=](const Interval& taken) {
                return left < taken.right + kGap && right > taken.left - kGap;
            });
        }
    }

    SpectrumLabels& spectrumLabels() {
        static SpectrumLabels labels;
        return labels;
    }

    SpectrumLabelLayer::SpectrumLabelLayer(SpectrumLabelRank rank, SpectrumLabels& display) : m_rank(rank), m_display(display) {
        m_display.add(this);
    }

    SpectrumLabelLayer::~SpectrumLabelLayer() { m_display.remove(this); }

    void SpectrumLabels::add(SpectrumLabelLayer* layer) {
        const auto after = std::upper_bound(m_layers.begin(), m_layers.end(), layer,
                                            [](const auto* a, const auto* b) { return a->m_rank < b->m_rank; });
        m_layers.insert(after, layer);
    }

    void SpectrumLabels::remove(SpectrumLabelLayer* layer) {
        m_layers.erase(std::remove(m_layers.begin(), m_layers.end(), layer), m_layers.end());
        m_placements.erase(std::remove_if(m_placements.begin(), m_placements.end(),
                                          [=](const Placement& p) { return p.layer == layer; }), m_placements.end());
        if (m_hovered.layer == layer) { m_hovered = {}; }
        if (m_clicked.layer == layer) { m_clicked = {}; }
    }

    void SpectrumLabels::prepare(const SpectrumView& view) {
        // They refer to labels that the layers may replace now.
        m_placements.clear();
        m_hovered = {};
        m_clicked = {};
        const auto layers = m_layers;
        for (auto* layer : layers) {
            // A callback may have destroyed another layer.
            if (std::find(m_layers.begin(), m_layers.end(), layer) == m_layers.end()) { continue; }
            const auto callback = layer->beforeLayout; // outlives a layer destroyed by it
            if (callback) { callback(view); }
        }
    }

    void SpectrumLabels::layout(const Geometry& geometry, const TextWidth& textWidth) {
        m_geometry = geometry;
        m_placements.clear();
        const auto& view = geometry.view;
        if (!(view.high > view.low) || geometry.right <= geometry.left) { return; }

        const double pixelsPerHz = (geometry.right - geometry.left) / (view.high - view.low);
        const float rowHeight = geometry.textHeight + kGap;
        std::vector<Row> topRows, bottomRows;
        const auto band = [&](bool top, int row) {
            const float y = top ? geometry.top + geometry.topInset + row * rowHeight
                                : geometry.bottom - geometry.bottomInset - row * rowHeight - geometry.textHeight;
            return Band{ y, y + geometry.textHeight };
        };
        for (const auto* layer : m_layers) {
            const auto& style = layer->m_style;
            // Rows that fit between the insets.
            const float height = geometry.bottom - geometry.top - geometry.topInset - geometry.bottomInset;
            const int fitting = static_cast<int>(height / rowHeight);
            const int rows = std::min(style.rows, fitting);
            if (rows <= 0) { continue; }
            auto& taken = style.top ? topRows : bottomRows;
            if (taken.size() < static_cast<size_t>(rows)) { taken.resize(rows); }
            // In a low area, rows from the other side reach into these.
            const auto& opposite = style.top ? bottomRows : topRows;
            const auto rowIsFree = [&](int row, float left, float right) {
                if (!isFree(taken[row], left, right)) { return false; }
                for (size_t other = 0; other < opposite.size(); ++other) {
                    if (meet(band(style.top, row), band(!style.top, static_cast<int>(other))) &&
                        !isFree(opposite[other], left, right)) { return false; }
                }
                return true;
            };

            for (size_t i = 0; i < layer->m_labels.size(); ++i) {
                const auto& label = layer->m_labels[i];
                if (!(label.frequency >= view.low && label.frequency <= view.high)) { continue; }

                Placement place{ layer, i };
                const float width = textWidth(label.text);
                place.line = geometry.left + static_cast<float>(std::round((label.frequency - view.low) * pixelsPerHz));
                place.text = style.centered ? place.line - width / 2 : place.line;
                place.left = place.text - kPadding;
                place.right = place.text + width + kPadding;

                int row = 0;
                while (row < rows && !rowIsFree(row, place.left, place.right)) { ++row; }
                if (row == rows) {
                    if (!style.pileUp) { continue; }
                    row = rows - 1;
                }
                taken[row].push_back({ place.left, place.right });

                place.top = band(style.top, row).top;
                place.bottom = band(style.top, row).bottom;
                m_placements.push_back(place);
            }
        }
    }

    SpectrumLabels::Target SpectrumLabels::hit(float x, float y) const {
        if (x < m_geometry.left || x >= m_geometry.right) { return {}; }
        // The last one drawn is on top.
        const auto found = std::find_if(m_placements.rbegin(), m_placements.rend(), [=](const Placement& p) {
            return x >= p.left && x < p.right && y >= p.top && y < p.bottom;
        });
        if (found == m_placements.rend()) { return {}; }
        return { found->layer, found->layer->m_labels[found->index].id };
    }

    bool SpectrumLabels::pointer(float x, float y, bool clicked, bool down) {
        if (m_pressed && !clicked) {
            m_pressed = down;
            return true;
        }
        m_pressed = false;
        if (!clicked && (down || m_pressedElsewhere)) {
            m_pressedElsewhere = down;
            return false;
        }
        m_hovered = hit(x, y);
        if (!m_hovered.layer) {
            m_pressedElsewhere = clicked;
            return false;
        }
        if (clicked) {
            m_clicked = m_hovered;
            m_pressed = down;
        }
        return true;
    }

    void SpectrumLabels::pointerAway(bool down) {
        if (!down) { m_pressed = false; }
    }

    void SpectrumLabels::dispatchClick() {
        const auto target = m_clicked;
        m_clicked = {};
        if (!target.layer) { return; }
        const auto callback = target.layer->onClick; // outlives a layer destroyed by it
        if (callback) { callback(target.id); }
    }

    std::optional<SpectrumLabelTooltip> SpectrumLabels::tooltip() const {
        if (!m_hovered.layer || !m_hovered.layer->onTooltip) { return {}; }
        const auto callback = m_hovered.layer->onTooltip;
        return callback(m_hovered.id);
    }
}
