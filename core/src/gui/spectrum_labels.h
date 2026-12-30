#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <utility>
#include <vector>

// Labels at frequencies of the spectrum, such as bookmarks and spots. A module
// says what they are and what a click does; the waterfall places and draws them
// and handles the mouse. App thread only. No ImGui here, so that modules and
// tests don't need it.
namespace gui {
    struct SpectrumLabel {
        uint64_t id;     // the module's own key, returned in the callbacks
        double frequency; // displayed Hz
        std::string text;
        uint32_t color;  // as ImU32; the text is black on a filled label
    };

    struct SpectrumLabelStyle {
        bool top = true;       // rows start at the top of the FFT, else at the bottom
        int rows = 8;
        bool filled = true;    // a box behind the text
        bool centered = true;  // on the frequency, else the text starts there
        bool pileUp = false;   // a label without a free row goes on the last one, else it is left out
        bool markTuned = false; // mark the label at the selected VFO's frequency
    };

    struct SpectrumLabelTooltip {
        std::string title;
        std::vector<std::string> lines;
    };

    // Displayed frequencies in Hz.
    struct SpectrumView {
        double low;
        double high;
    };

    // Who takes the rows first where layers share a side.
    enum class SpectrumLabelRank { Bookmarks, Spots };

    class SpectrumLabels;

    // The display the main waterfall shows.
    SpectrumLabels& spectrumLabels();

    // The labels of one module, a member of it: they disappear with it. The
    // display must outlive the layer. A callback may change or destroy its layer.
    class SpectrumLabelLayer {
    public:
        explicit SpectrumLabelLayer(SpectrumLabelRank rank, SpectrumLabels& display = spectrumLabels());
        ~SpectrumLabelLayer();
        SpectrumLabelLayer(const SpectrumLabelLayer&) = delete;
        SpectrumLabelLayer& operator=(const SpectrumLabelLayer&) = delete;

        void setStyle(const SpectrumLabelStyle& style) { m_style = style; }
        const SpectrumLabelStyle& style() const { return m_style; }
        // Replaces all labels. The first ones get the best rows. Labels outside
        // of the view are not shown; the module needn't sort them out.
        void setLabels(std::vector<SpectrumLabel> labels) { m_labels = std::move(labels); }
        const std::vector<SpectrumLabel>& labels() const { return m_labels; }

        // In every frame before the labels are placed. For a module that loads
        // its labels for the view; call setLabels() only when they change.
        std::function<void(const SpectrumView&)> beforeLayout;
        // After the waterfall was drawn, with none of its locks held.
        std::function<void(uint64_t id)> onClick;
        std::function<SpectrumLabelTooltip(uint64_t id)> onTooltip;

    private:
        friend class SpectrumLabels;

        const SpectrumLabelRank m_rank;
        SpectrumLabels& m_display;
        SpectrumLabelStyle m_style;
        std::vector<SpectrumLabel> m_labels;
    };

    // The waterfall's side: in every frame prepare(), layout(), pointer() if the
    // mouse is over the waterfall, then dispatchClick() and tooltip().
    class SpectrumLabels {
    public:
        // Of the FFT area, in pixels.
        struct Geometry {
            float left, top, right, bottom;
            float topInset = 0.0f;    // taken by the band plan
            float bottomInset = 0.0f;
            float textHeight;
            SpectrumView view;
        };
        using TextWidth = std::function<float(const std::string&)>;

        // The box reaches out of the FFT area where a label is at its edge.
        struct Placement {
            const SpectrumLabelLayer* layer;
            size_t index;
            float left, top, right, bottom;
            float line; // position of the frequency
            float text; // left end of the text
        };

        // Not under a lock: runs the layers' beforeLayout.
        void prepare(const SpectrumView& view);
        void layout(const Geometry& geometry, const TextWidth& textWidth);
        // In drawing order.
        const std::vector<Placement>& placements() const { return m_placements; }

        // True if the mouse belongs to a label: hovering it, or from the press on
        // it until the release. A press that began elsewhere passes over labels,
        // and the spectrum gets the next call after its release too.
        // clicked: pressed in this frame.
        bool pointer(float x, float y, bool clicked, bool down);
        // The mouse is not over the waterfall.
        void pointerAway(bool down);

        // Not under a lock: these run the layers' callbacks.
        void dispatchClick();
        std::optional<SpectrumLabelTooltip> tooltip() const;

    private:
        friend class SpectrumLabelLayer;

        struct Target {
            const SpectrumLabelLayer* layer = nullptr;
            uint64_t id = 0;
        };

        void add(SpectrumLabelLayer* layer);
        void remove(SpectrumLabelLayer* layer);
        Target hit(float x, float y) const;

        std::vector<SpectrumLabelLayer*> m_layers; // by rank
        std::vector<Placement> m_placements;
        Geometry m_geometry{};
        Target m_hovered;
        Target m_clicked;
        bool m_pressed = false; // on a label, until the release
        bool m_pressedElsewhere = false; // until the spectrum has seen the release
    };
}
