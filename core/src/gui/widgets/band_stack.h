#pragma once
#include <gui/widgets/band_mapping.h>
#include <module.h>
#include <radio_interface.h>
#include <algorithm>
#include <array>
#include <cassert>
#include <optional>
#include <string>

namespace bandplan {
    struct Band_t;
    struct BandPlan_t;
}

// One band stacking register: a previously operated frequency and mode, in the
// IC-705 sense -- "when you change the operating band or the Register, the
// previously operated frequency and mode are stored". See
// doc/research/band-stacking.md for what the reference implementations keep.
struct BandRegister {
    double freq = 0;  // VFO tune frequency, Hz, display domain
    // RADIO_IFACE_MODE_*, or -1 when recall should resolve the current band-plan
    // default. Slot population is represented separately by std::optional.
    int mode = -1;
};

// One band's fixed three-register set, with slot 0 current. Partial pushes move
// only the prefix through the first empty position; full stacks rotate all three.
class BandRegisterSet {
public:
    static constexpr std::size_t SIZE = 3;
    using Slot = std::optional<BandRegister>;

    constexpr std::size_t size() const noexcept { return SIZE; }
    const Slot& operator[](std::size_t index) const {
        assert(index < SIZE);
        return slots[index];
    }
    const Slot& top() const { return slots[0]; }

    // Loader/building primitive which preserves the physical slot number.
    bool setSlot(std::size_t index, const BandRegister& reg) {
        assert(index < SIZE);
        slots[index] = reg;
        return true;
    }
    // Set the top register if it was not set yet. Returns false if the top was already populated.
    bool seedTop(const BandRegister& reg) {
        if (slots[0]) { return false; }
        slots[0] = reg;
        return true;
    }
    void storeTop(const BandRegister& reg) { slots[0] = reg; }
    // Before the stack is full, push the occupied prefix through its first
    // empty position and then store the current state at the top. Once full,
    // overwrite the top with the current state and rotate all three positions
    // right, recalling the old third position.
    void repeatWithCurrent(const BandRegister& current) {
        const auto empty = std::find_if(
            slots.begin(),
            slots.end(),
            [](const Slot& slot) { return !slot; });
        if (empty != slots.end()) {
            std::rotate(slots.begin(), empty, empty + 1);
            slots[0] = current;
            return;
        }
        slots[0] = current;
        std::rotate(slots.begin(), slots.end() - 1, slots.end());
    }
    // Select a populated slot, or first materialize the selected empty slot.
    // Returns the selected register now at slot 0, or nullopt on no target.
    std::optional<BandRegister> select(
        std::size_t index,
        std::optional<BandRegister> materialization = std::nullopt)
    {
        assert(index < SIZE);
        if (!slots[index]) {
            if (!materialization) { return std::nullopt; }
            slots[index] = *materialization;
        }
        std::rotate(
            slots.begin(),
            slots.begin() + index,
            slots.begin() + index + 1);
        return slots[0];
    }

private:
    std::array<Slot, SIZE> slots{};
};

enum class BandRecallResult {
    NoTarget,
    Recalled
};

// Frozen register-popup contents. Opening the active band's popup first commits
// the current operating state to slot 0, then takes this snapshot. Subsequent
// radio changes do not rewrite the list underneath the user.
struct BandRegisterPopupSnapshot {
    BandRegisterSet registers;
    bool canMaterializeEmpty = false;
};

// Pure open transition used by BandStack and its contract tests. storedChanged
// means the prepared registers must be persisted before the popup is shown.
struct BandRegisterPopupPreparation {
    BandRegisterPopupSnapshot snapshot;
    bool storedChanged = false;
};

BandRegisterPopupPreparation prepareBandRegisterPopup(
    const BandRegisterSet& storedRegisters,
    std::optional<BandRegister> current,
    std::optional<BandRegister> fallback,
    bool targetIsActive);

// The band stacking data layer: what is remembered per band, and what happens
// when the user asks for one.
//
// The frequency-input band grid is a view over this. It draws keys and register lists and
// reports gestures; every decision -- which register, which frequency, which
// mode, what to write back, what a first visit means -- is made here.
//
// Threading contract:
//   - UI thread only. Nothing here is called from the tune path, so rigctl's
//     network thread (doc/design/threading.md §3) never reaches this state:
//     the current frequency is sampled, never pushed in.
//
// The config is the store. Each stable band_id owns three rotating optional
// entries; entry 0 is the currently selected checkpoint, so no separate
// register pointer exists. The instance keeps the band picker and
// lifecycle hooks behind one API. See doc/design/band-stack.md.
class BandStack {
public:
    // A register-popup open is a persistent checkpoint. For the visibly active
    // band, store the current VFO in slot 0 even when that slot was populated.
    // Otherwise seed only an empty top from the supplied band default. The
    // returned snapshot remains frozen while the popup is open.
    BandRegisterPopupSnapshot openRegisters(
        const freq_input::BandMapping& mapping,
        double defaultFrequency,
        const freq_input::BandMapping* activeMapping);

    // Pure visible-page resolution. The preferred service wins when it contains
    // the frequency; otherwise the first match in another visible service wins.
    const freq_input::BandMapping* resolveBandForServices(
        freq_input::BandServiceSet services,
        freq_input::BandService preferredService,
        double frequency) const;

    // A band-key tap. `activeMapping` is the visible source selected by
    // resolveBandForServices(), not a globally inferred write-back target.
    // Repeating that band pushes into the first empty entry without overwriting
    // the previous top. Once full, it stores the current state and rotates all
    // three entries right before recalling the resulting entry 0.
    void selectBand(
        const freq_input::BandMapping& mapping,
        double defaultFrequency,
        const freq_input::BandMapping* activeMapping);

    // Navigation fallback for a legacy row which has no stable identity. It
    // can tune the row but deliberately cannot own band-stack registers.
    void selectLegacySegment(
        const bandplan::Band_t& segment,
        const freq_input::BandMapping* activeMapping);

    // A register-list pick. The visible source is sampled again at selection
    // time. A populated row 1 or 2 stores that state before promotion. An empty
    // row materializes the state directly and promotes it without overwriting
    // the old top. Row 0 recalls the frozen value shown by the popup.
    BandRecallResult recallRegister(
        const freq_input::BandMapping& mapping,
        int index,
        const freq_input::BandMapping* activeMapping,
        const BandRegisterPopupSnapshot& openedSnapshot);

    // Persist the current band memory when closing or suspending the
    // application. Matching is restricted to the current service.
    void commitCurrentBand();

private:
    // Keep in sync with heuristic_mode() in scripts/enrich_bandplans.py.
    static int heuristicMode(
        freq_input::BandService service,
        freq_input::BandFamily family,
        double frequency);
    static int resolvedMode(
        const bandplan::Band_t& segment,
        double frequency,
        int mode);
    static std::optional<BandRegister> captureRegister(
        const bandplan::BandPlan_t* plan,
        const freq_input::BandMapping& mapping,
        double frequency,
        int mode);
    static std::optional<BandRegister> defaultRegister(
        const bandplan::BandPlan_t* plan,
        const freq_input::BandMapping& mapping,
        double frequency);
    void applyTarget(
        const freq_input::BandMapping& mapping,
        const BandRegister& target);
    void applySegmentTarget(
        const bandplan::Band_t& segment,
        double freq,
        int mode);
    int currentMode() const;        // -1 when the selected VFO is not a radio
};

namespace gui {
    SDRPP_EXPORT BandStack bandStack;
}
