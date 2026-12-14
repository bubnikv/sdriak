#include "smgui.h"
#include "style.h"
#include <gui/widgets/stepped_slider.h>
#include <gui/gui.h>
#include <algorithm>
#include <charconv>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <limits>
#include <string_view>
#include <utility>

namespace SmGui {
    std::map<FormatString, const char*> fmtStr = {
        { FMT_STR_NONE, "" },
        { FMT_STR_INT_DEFAULT, "%d" },
        { FMT_STR_INT_DB, "%d dB" },
        { FMT_STR_FLOAT_DEFAULT, "%f" },
        { FMT_STR_FLOAT_NO_DECIMAL, "%.0f" },
        { FMT_STR_FLOAT_ONE_DECIMAL, "%.1f" },
        { FMT_STR_FLOAT_TWO_DECIMAL, "%.2f" },
        { FMT_STR_FLOAT_THREE_DECIMAL, "%.3f" },
        { FMT_STR_FLOAT_DB_NO_DECIMAL, "%.0f dB" },
        { FMT_STR_FLOAT_DB_ONE_DECIMAL, "%.1f dB" },
        { FMT_STR_FLOAT_DB_TWO_DECIMAL, "%.2f dB" },
        { FMT_STR_FLOAT_DB_THREE_DECIMAL, "%.3f dB" }
    };

    DrawList* rdl = NULL;
    static bool recordBoundedStartupInts = false;
    bool forceSyncForNext = false;
    std::string diffId = "";
    DrawListElem diffValue;
    bool nextItemFillWidth = false;
    bool serverMode = false;
    // Server mode only. A widget drawn disabled cannot have been changed by
    // the operator, so a diff that reaches it is stale (sent before the
    // server disabled it) and must not be applied.
    int disabledDepth = 0;
    // Set when the current diff named a widget drawn disabled.
    bool diffRejected = false;

    bool diffMatches(const char* label) {
        if (diffId != label) { return false; }
        if (disabledDepth > 0) {
            diffRejected = true;
            return false;
        }
        return true;
    }

    std::string ImStrToString(const char* imstr) {
        int len = 0;
        const char* end = imstr;
        while (*end) { end += strlen(end) + 1; }
        return std::string(imstr, end);
    }

    void init(bool server) {
        serverMode = server;
    }
    
    // Rec/Play functions
    void setDiff(std::string id, SmGui::DrawListElem value) {
        diffId = id;
        diffValue = value;
        disabledDepth = 0;
        diffRejected = false;
    }

    bool takeDiffRejected() {
        return std::exchange(diffRejected, false);
    }

    // TODO: Add getDiff function for client

    void startRecord(DrawList* dl, bool boundedStartupInts) {
        rdl = dl;
        recordBoundedStartupInts = boundedStartupInts;
    }

    void stopRecord() {
        rdl = NULL;
    }

    static std::string encodePrerequisites(const std::vector<std::string>& ids) {
        std::string prerequisites;
        for (const auto& id : ids) {
            prerequisites += id;
            prerequisites.push_back('\0');
        }
        return prerequisites;
    }

    void RecordStartupControl(const source_controls::StartupControl& control) {
        if (!rdl) { return; }
        rdl->pushStep(DRAW_STEP_STARTUP_CONTROL, true, true);
        rdl->pushString(control.id);
        if (const auto* text = std::get_if<std::string>(&control.value)) { rdl->pushString(*text); }
        else if (const auto* number = std::get_if<int>(&control.value)) { rdl->pushInt(*number); }
        else { rdl->pushBool(std::get<bool>(control.value)); }
        rdl->pushString(control.label);
        rdl->pushInt(control.min);
        rdl->pushInt(control.max);
        rdl->pushString(encodePrerequisites(control.prerequisites));
    }

    bool StartupAction(const char* id, const char* label, const std::vector<std::string>& prerequisites) {
        if (!serverMode) { return Button((std::string(label) + "###" + id).c_str()); }
        if (rdl) {
            rdl->pushStep(DRAW_STEP_STARTUP_ACTION, true);
            rdl->pushString(id);
            rdl->pushString(label);
            rdl->pushString(encodePrerequisites(prerequisites));
            forceSyncForNext = false;
        }
        return diffMatches(id);
    }

    #define SET_DIFF_VOID(id)       diffId = id; diffValue.type = DRAW_LIST_ELEM_TYPE_BOOL; syncRequired = elem.forceSync; if (diffIsEvent) { *diffIsEvent = true; }
    #define SET_DIFF_BOOL(id, bo)   diffId = id; diffValue.type = DRAW_LIST_ELEM_TYPE_BOOL; diffValue.b = bo; syncRequired = elem.forceSync;
    #define SET_DIFF_INT(id, in)    diffId = id; diffValue.type = DRAW_LIST_ELEM_TYPE_INT; diffValue.i = in; syncRequired = elem.forceSync;
    #define SET_DIFF_FLOAT(id, fl)  diffId = id; diffValue.type = DRAW_LIST_ELEM_TYPE_FLOAT; diffValue.f = fl; syncRequired = elem.forceSync;
    #define SET_DIFF_DOUBLE(id, db) diffId = id; diffValue.type = DRAW_LIST_ELEM_TYPE_DOUBLE; diffValue.d = db; syncRequired = elem.forceSync;
    #define SET_DIFF_STRING(id, st) diffId = id; diffValue.type = DRAW_LIST_ELEM_TYPE_STRING; diffValue.str = st; syncRequired = elem.forceSync;

    std::string StartupEdits::text(const char* label, const char* current) const {
        const auto draft = drafts.find(label);
        return draft == drafts.end() ? std::string(current) : draft->second.value;
    }

    std::optional<int> StartupEdits::integer(const char* label, int current) const {
        const auto draft = drafts.find(label);
        if (draft == drafts.end()) { return current; }
        const auto& text = draft->second.value;
        int value = 0;
        const auto result = std::from_chars(text.data(), text.data() + text.size(), value);
        if (result.ec != std::errc{} || result.ptr != text.data() + text.size() || value < 0) { return std::nullopt; }
        return value;
    }

    bool StartupEdits::checked(const char* label, bool current) const {
        const auto draft = drafts.find(label);
        return draft == drafts.end() ? current : draft->second.value == "1";
    }

    bool StartupEdits::ready(const char* label) const {
        const auto draft = drafts.find(label);
        return draft != drafts.end() && draft->second.ready;
    }

    void StartupEdits::markSubmitted(const std::string& label) {
        const auto draft = drafts.find(label);
        if (draft != drafts.end()) { draft->second.ready = false; }
    }

    void StartupEdits::markSubmitted() {
        for (auto& entry : drafts) { entry.second.ready = false; }
    }

    void StartupEdits::markRejected(const std::string& id, const DrawListElem& value, const std::string& reason) {
        const auto draft = drafts.find(id);
        if (draft == drafts.end()) { return; }
        bool matches = false;
        switch (value.type) {
        case DRAW_LIST_ELEM_TYPE_INT: matches = integer(id.c_str(), 0) == value.i; break;
        case DRAW_LIST_ELEM_TYPE_BOOL: matches = checked(id.c_str(), false) == value.b; break;
        case DRAW_LIST_ELEM_TYPE_STRING: matches = draft->second.value == value.str; break;
        default: break;
        }
        if (matches) {
            draft->second.rejection = reason.empty() ? "The server did not accept this value. Edit it and try again." : reason;
        }
    }

    static std::string startupFieldName(const std::string& id) {
        auto name = id.substr(0, id.find("##"));
        return name.empty() ? "the startup setting" : name;
    }

    void StartupEdits::drawRejection(const char* label, const char* displayLabel) const {
        const auto draft = drafts.find(label);
        if (draft == drafts.end() || draft->second.rejection.empty()) { return; }
        const auto name = displayLabel ? std::string(displayLabel) : startupFieldName(label);
        ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 0.35f, 0.35f, 1.0f));
        ImGui::TextWrapped("%s - %s", name.c_str(), draft->second.rejection.c_str());
        ImGui::PopStyleColor();
    }

    void StartupEdits::record(const char* label, const std::string& value, const std::string& current, bool ready) {
        if (value == current) { drafts.erase(label); }
        else { drafts.insert_or_assign(label, Draft{value, ready}); }
    }

    void StartupEdits::observeTextEdit(const char* label, const std::string& before, const char* after,
                                      const std::string& current, bool changed) {
        if (ImGui::IsItemActivated()) {
            editStarts.insert_or_assign(label, before);
            // The operator can reopen a field before its blur edit was sent.
            const auto draft = drafts.find(label);
            if (draft != drafts.end()) { draft->second.ready = false; }
        }
        if (changed) { record(label, after, current); }
        if (ImGui::IsItemDeactivated()) {
            const auto start = editStarts.find(label);
            // Escape can report deactivation after edit, even when it
            // restores the value that was visible at the start of this edit.
            const bool enabled = !(ImGui::GetItemFlags() & ImGuiItemFlags_Disabled);
            if (enabled && ImGui::IsItemDeactivatedAfterEdit() && (start == editStarts.end() || start->second != after)) {
                record(label, after, current, true);
            }
            if (start != editStarts.end()) { editStarts.erase(start); }
        }
    }

    void StartupEdits::inputText(const char* label, const char* current, size_t capacity, const char* displayLabel) {
        char buffer[4096];
        capacity = std::clamp<size_t>(capacity, 1, sizeof(buffer));
        const auto draft = text(label, current);
        std::snprintf(buffer, capacity, "%s", draft.c_str());
        const auto widgetLabel = displayLabel ? std::string(displayLabel) + "###" + label : std::string{};
        const bool changed = ImGui::InputText(displayLabel ? widgetLabel.c_str() : label, buffer, capacity);
        observeTextEdit(label, draft, buffer, current, changed);
        drawRejection(label, displayLabel);
    }

    static std::string startupIntError(std::optional<int> value, std::optional<StartupIntRange> range) {
        if (!value) { return "Enter a whole number"; }
        if (range && (*value < range->min || *value > range->max)) {
            return "Enter a value between " + std::to_string(range->min) + " and " + std::to_string(range->max);
        }
        return {};
    }

    void StartupEdits::inputInt(const char* label, int current, int step, int stepFast,
                                std::optional<StartupIntRange> range, const char* displayLabel) {
        const std::string original = std::to_string(current);
        const auto draft = text(label, original.c_str());
        char buffer[32];
        std::snprintf(buffer, sizeof(buffer), "%s", draft.c_str());
        // Keep ImGui's normalization of full-width digits and reject the
        // punctuation that CharsDecimal also allows.
        constexpr auto flags = ImGuiInputTextFlags_CharsDecimal | ImGuiInputTextFlags_AutoSelectAll |
                               ImGuiInputTextFlags_CallbackCharFilter;
        const auto digitsOnly = [](ImGuiInputTextCallbackData* data) -> int {
            return data->EventChar < '0' || data->EventChar > '9';
        };
        if (!step) {
            const auto widgetLabel = displayLabel ? std::string(displayLabel) + "###" + label : std::string{};
            const bool changed = ImGui::InputText(displayLabel ? widgetLabel.c_str() : label, buffer, sizeof(buffer), flags, digitsOnly);
            observeTextEdit(label, draft, buffer, original, changed);
        }
        else {
            ImGui::BeginGroup();
            ImGui::PushID(label);
            const float button = ImGui::GetFrameHeight();
            const float gap = ImGui::GetStyle().ItemInnerSpacing.x;
            ImGui::SetNextItemWidth(std::max(1.0f, ImGui::CalcItemWidth() - 2 * (button + gap)));
            const bool changed = ImGui::InputText("##value", buffer, sizeof(buffer), flags, digitsOnly);
            observeTextEdit(label, draft, buffer, original, changed);
            ImGui::PushItemFlag(ImGuiItemFlags_ButtonRepeat, true);
            ImGui::SameLine(0, gap);
            const bool decrease = ImGui::Button("-", ImVec2(button, button));
            ImGui::SameLine(0, gap);
            const bool increase = ImGui::Button("+", ImVec2(button, button));
            ImGui::PopItemFlag();
            if (decrease || increase) {
                const int amount = ImGui::GetIO().KeyCtrl && stepFast ? stepFast : step;
                const int64_t value = integer(label, current).value_or(current);
                const auto next = std::clamp<int64_t>(value + (increase ? int64_t(amount) : -int64_t(amount)),
                                                     range ? range->min : 0,
                                                     range ? range->max : std::numeric_limits<int>::max());
                record(label, std::to_string(next), original, true);
            }
            ImGui::PopID();
            const char* end = ImGui::FindRenderedTextEnd(label);
            if (end != label) {
                ImGui::SameLine(0, gap);
                ImGui::TextUnformatted(label, end);
            }
            ImGui::EndGroup();
        }
        if (ready(label)) {
            const auto error = startupIntError(integer(label, current), range);
            if (!error.empty()) { ImGui::TextWrapped("%s", error.c_str()); }
        }
        drawRejection(label, displayLabel);
    }

    void StartupEdits::checkbox(const char* label, bool current, const char* displayLabel) {
        bool value = checked(label, current);
        const auto widgetLabel = displayLabel ? std::string(displayLabel) + "###" + label : std::string{};
        if (ImGui::Checkbox(displayLabel ? widgetLabel.c_str() : label, &value)) {
            record(label, value ? "1" : "0", current ? "1" : "0", true);
        }
        drawRejection(label, displayLabel);
    }

    static bool isStartupStep(const DrawListElem& elem) {
        return elem.type == DRAW_LIST_ELEM_TYPE_DRAW_STEP && elem.applyOnPlay &&
               (elem.step == DRAW_STEP_INPUT_TEXT || elem.step == DRAW_STEP_INPUT_INT ||
                elem.step == DRAW_STEP_BOUNDED_STARTUP_INT || elem.step == DRAW_STEP_CHECKBOX ||
                elem.step == DRAW_STEP_STARTUP_CONTROL);
    }

    const DrawListElem* DrawList::startupValue(const std::string& id) const {
        for (size_t i = 0; i + 2 < elements.size(); ++i) {
            if (isStartupStep(elements[i]) && elements[i + 1].str == id) { return &elements[i + 2]; }
        }
        return nullptr;
    }

    bool DrawList::isTypedStartupControl(const std::string& id) const {
        return std::any_of(startupOrder.begin(), startupOrder.end(), [&](const StartupEntry& entry) {
            return elements[entry.offset].step == DRAW_STEP_STARTUP_CONTROL && elements[entry.offset + 1].str == id;
        });
    }

    const std::vector<std::string>* DrawList::startupActionPrerequisites(const std::string& id) const {
        const auto action = startupActions.find(id);
        return action == startupActions.end() ? nullptr : &action->second;
    }

    std::string StartupEdits::collect(const DrawList& menu, std::vector<StartupChange>& changes, bool readyOnly,
                                    const std::vector<std::string>* prerequisites) {
        changes.clear();
        if (drafts.empty()) { return {}; }
        if (!readyOnly && !prerequisites) {
            bool removed = false;
            for (auto draft = drafts.begin(); draft != drafts.end();) {
                if (menu.startupValue(draft->first)) { ++draft; }
                else { draft = drafts.erase(draft); removed = true; }
            }
            if (removed) { return "A startup field changed on the server. Review the source settings before pressing Play again"; }
        }

        bool earlierDraftPending = false;
        for (const auto& entry : menu.startupOrder) {
            const auto i = entry.offset;
            const auto& step = menu.elements[i];
            const bool typed = step.step == DRAW_STEP_STARTUP_CONTROL;
            const std::string& id = menu.elements[i + 1].str;
            if (prerequisites && std::find(prerequisites->begin(), prerequisites->end(), id) == prerequisites->end()) { continue; }
            const auto draft = drafts.find(id);
            if (draft == drafts.end()) { continue; }
            const bool waitsForEarlierEdits = typed
                ? std::any_of(entry.prerequisites.begin(), entry.prerequisites.end(), [&](const std::string& key) { return has(key.c_str()); })
                : step.step == DRAW_STEP_CHECKBOX && earlierDraftPending;
            if (readyOnly && waitsForEarlierEdits) { continue; }
            const auto& current = menu.elements[i + 2];
            DrawListElem value{};
            value.type = current.type;
            bool unchanged;
            if (current.type == DRAW_LIST_ELEM_TYPE_INT) {
                const auto parsed = integer(id.c_str(), current.i);
                const auto range = typed ? std::optional{StartupIntRange{menu.elements[i + 4].i, menu.elements[i + 5].i}}
                    : step.step == DRAW_STEP_BOUNDED_STARTUP_INT
                    ? std::optional{StartupIntRange{menu.elements[i + 5].i, menu.elements[i + 6].i}}
                    : std::nullopt;
                if (auto error = startupIntError(parsed, range); !error.empty()) {
                    if (!readyOnly) { return error + " for " + (typed ? menu.elements[i + 3].str : startupFieldName(id)); }
                    earlierDraftPending = true;
                    continue;
                }
                value.i = *parsed;
                unchanged = value.i == current.i;
            }
            else if (current.type == DRAW_LIST_ELEM_TYPE_BOOL) {
                value.b = checked(id.c_str(), current.b);
                unchanged = value.b == current.b;
            }
            else {
                value.str = draft->second.value;
                unchanged = value.str == current.str;
            }
            // The checkbox's current value may belong to a different endpoint
            // from the one earlier drafts will select.
            if (unchanged && !waitsForEarlierEdits) { drafts.erase(draft); continue; }
            // Independent fields can apply while an earlier draft needs
            // correction. Dependent fields must wait for that draft to clear.
            if (readyOnly && !draft->second.ready) {
                earlierDraftPending = true;
                continue;
            }
            changes.push_back({id, std::move(value)});
            earlierDraftPending = true;
            if (readyOnly) { break; }
        }
        return {};
    }

    void DrawList::draw(std::string& diffId, DrawListElem& diffValue, bool& syncRequired, bool waitingForSync, bool* diffIsEvent) {
        draw(diffId, diffValue, syncRequired, waitingForSync, diffIsEvent, nullptr);
    }

    void DrawList::draw(std::string& diffId, DrawListElem& diffValue, bool& syncRequired, bool waitingForSync,
                        bool* diffIsEvent, const char* disabledCombo) {
        drawImpl(diffId, diffValue, syncRequired, waitingForSync, diffIsEvent, disabledCombo, nullptr, false);
    }

    void DrawList::draw(std::string& diffId, DrawListElem& diffValue, bool& syncRequired, bool waitingForSync,
                        bool* diffIsEvent, const char* disabledCombo, StartupEdits& edits, bool startupLocked) {
        drawImpl(diffId, diffValue, syncRequired, waitingForSync, diffIsEvent, disabledCombo, &edits, startupLocked);
    }

    void DrawList::drawImpl(std::string& diffId, DrawListElem& diffValue, bool& syncRequired, bool waitingForSync,
                            bool* diffIsEvent, const char* disabledCombo, StartupEdits* edits, bool startupLocked) {
        int elemCount = elements.size();
        nextItemFillWidth = false;

        constexpr ImGuiInputTextFlags inputFlags =
            ImGuiInputTextFlags_CharsDecimal | ImGuiInputTextFlags_CharsHexadecimal | ImGuiInputTextFlags_CharsScientific |
            ImGuiInputTextFlags_CharsUppercase | ImGuiInputTextFlags_CharsNoBlank | ImGuiInputTextFlags_ReadOnly |
            ImGuiInputTextFlags_AutoSelectAll | ImGuiInputTextFlags_NoHorizontalScroll | ImGuiInputTextFlags_NoUndoRedo;
        // Remote menus cannot supply callbacks or use ImGui's internal flags.
        constexpr ImGuiInputTextFlags textFlags = inputFlags | ImGuiInputTextFlags_AllowTabInput |
            ImGuiInputTextFlags_EnterReturnsTrue | ImGuiInputTextFlags_Password | ImGuiInputTextFlags_AlwaysOverwrite |
            ImGuiInputTextFlags_EscapeClearsAll | ImGuiInputTextFlags_ElideLeft;
        constexpr ImGuiInputTextFlags numericFlags = inputFlags | ImGuiInputTextFlags_AlwaysOverwrite |
            ImGuiInputTextFlags_ParseEmptyRefVal | ImGuiInputTextFlags_DisplayEmptyRefVal;

        const auto skipScope = [&](int& i, DrawStep begin, DrawStep end) {
            int depth = 1;
            while (i < elemCount && depth) {
                const auto& item = elements[i++];
                if (item.type != DRAW_LIST_ELEM_TYPE_DRAW_STEP) { continue; }
                if (item.step == begin) { ++depth; }
                if (item.step == end) { --depth; }
            }
        };
        for (int i = 0; i < elemCount;) {
            // Get element
            DrawListElem& elem = elements[i++];
            if (elem.type != DRAW_LIST_ELEM_TYPE_DRAW_STEP) { continue; }

            bool disable = false;
            const bool draft = edits && isStartupStep(elem);
            if (draft || elem.step == DRAW_STEP_STARTUP_ACTION) { disable = startupLocked; }
            else if (waitingForSync) {
                switch (elem.step) {
                case DRAW_STEP_INPUT_TEXT:
                    disable = !(elements[i+3].i & ImGuiInputTextFlags_EnterReturnsTrue);
                    break;
                case DRAW_STEP_INPUT_INT:
                case DRAW_STEP_BOUNDED_STARTUP_INT:
                case DRAW_STEP_COMBO:
                case DRAW_STEP_BUTTON:
                case DRAW_STEP_RADIO_BUTTON:
                case DRAW_STEP_SLIDER_INT:
                case DRAW_STEP_SLIDER_FLOAT_WITH_STEPS:
                case DRAW_STEP_INPUT_FLOAT:
                case DRAW_STEP_INPUT_DOUBLE:
                case DRAW_STEP_CHECKBOX:
                case DRAW_STEP_SLIDER_FLOAT:
                    disable = true;
                    break;
                default:
                    break;
                }
            }
            if (disabledCombo && elem.step == DRAW_STEP_COMBO && elements[i].str == disabledCombo) {
                disable = true;
                // Match BeginCombo's popup ID so a combo already open when
                // Play was pressed closes along with the local lock.
                const ImGuiID popup = ImHashStr("##ComboPopup", 0, ImGui::GetID(disabledCombo));
                if (ImGui::IsPopupOpen(popup, ImGuiPopupFlags_None)) {
                    ImGui::ClosePopupToLevel(ImGui::GetCurrentContext()->BeginPopupStack.Size, true);
                }
            }
            if (disable) { ImGui::BeginDisabled(); }

            // Format calls
            if (elem.step == DRAW_STEP_FILL_WIDTH) { FillWidth(); }
            else if (elem.step == DRAW_STEP_SAME_LINE) { SameLine(); }
            else if (elem.step == DRAW_STEP_BEGIN_DISABLED) { BeginDisabled(); }
            else if (elem.step == DRAW_STEP_END_DISABLED) { EndDisabled(); }
            else if (elem.step == DRAW_STEP_SEPARATOR) { Separator(); }

            // Widget Calls
            else if (elem.step == DRAW_STEP_COMBO) {
                if (Combo(elements[i].str.c_str(), &elements[i+1].i, elements[i+2].str.c_str(), elements[i+3].i)) {
                    SET_DIFF_INT(elements[i].str, elements[i+1].i);
                }
                i += 4;
            }
            else if (elem.step == DRAW_STEP_BUTTON) {
                if (Button(elements[i].str.c_str(), ImVec2(elements[i+1].f, elements[i+2].f))) {
                    SET_DIFF_VOID(elements[i].str);
                }
                i += 3;
            }
            else if (elem.step == DRAW_STEP_COLUMNS) {
                Columns(elements[i].i, elements[i+1].str.c_str(), elements[i+2].b);
                i += 3;
            }
            else if (elem.step == DRAW_STEP_NEXT_COLUMN) { NextColumn(); }
            else if (elem.step == DRAW_STEP_RADIO_BUTTON) {
                if (RadioButton(elements[i].str.c_str(), elements[i+1].b)) {
                    SET_DIFF_VOID(elements[i].str);
                }
                i += 2;
            }
            else if (elem.step == DRAW_STEP_BEGIN_GROUP) { BeginGroup(); }
            else if (elem.step == DRAW_STEP_END_GROUP) { EndGroup(); }
            else if (elem.step == DRAW_STEP_LEFT_LABEL) {
                LeftLabel(elements[i].str.c_str());
                i++;
            }
            else if (elem.step == DRAW_STEP_SLIDER_INT) {
                if (SliderInt(elements[i].str.c_str(), &elements[i+1].i, elements[i+2].i, elements[i+3].i, (FormatString)elements[i+4].i, elements[i+5].i)) {
                    SET_DIFF_INT(elements[i].str, elements[i+1].i);
                }
                i += 6;
            }
            else if (elem.step == DRAW_STEP_SLIDER_FLOAT_WITH_STEPS) {
                if (SliderFloatWithSteps(elements[i].str.c_str(), &elements[i+1].f, elements[i+2].f, elements[i+3].f, elements[i+4].f, (FormatString)elements[i+5].i)) {
                    SET_DIFF_FLOAT(elements[i].str, elements[i+1].f);
                }
                i += 6;
            }
            else if (elem.step == DRAW_STEP_INPUT_INT || elem.step == DRAW_STEP_BOUNDED_STARTUP_INT) {
                const bool bounded = elem.step == DRAW_STEP_BOUNDED_STARTUP_INT;
                if (draft) {
                    const auto range = bounded ? std::optional{StartupIntRange{elements[i+4].i, elements[i+5].i}} : std::nullopt;
                    edits->inputInt(elements[i].str.c_str(), elements[i+1].i, elements[i+2].i, elements[i+3].i, range);
                }
                else if (InputInt(elements[i].str.c_str(), &elements[i+1].i, elements[i+2].i, elements[i+3].i,
                                  bounded ? 0 : elements[i+4].i & numericFlags)) {
                    SET_DIFF_INT(elements[i].str, elements[i+1].i);
                }
                i += bounded ? 6 : 5;
            }
            else if (elem.step == DRAW_STEP_INPUT_FLOAT) {
                if (InputFloat(elements[i].str.c_str(), &elements[i+1].f, elements[i+2].f, elements[i+3].f, elements[i+4].str.c_str(), elements[i+5].i & numericFlags)) {
                    SET_DIFF_FLOAT(elements[i].str, elements[i+1].f);
                }
                i += 6;
            }
            else if (elem.step == DRAW_STEP_INPUT_DOUBLE) {
                if (InputDouble(elements[i].str.c_str(), &elements[i+1].d, elements[i+2].d, elements[i+3].d, elements[i+4].str.c_str(), elements[i+5].i & numericFlags)) {
                    SET_DIFF_DOUBLE(elements[i].str, elements[i+1].d);
                }
                i += 6;
            }
            else if (elem.step == DRAW_STEP_CHECKBOX) {
                if (draft) { edits->checkbox(elements[i].str.c_str(), elements[i+1].b); }
                else if (Checkbox(elements[i].str.c_str(), &elements[i+1].b)) {
                    SET_DIFF_BOOL(elements[i].str, elements[i+1].b);
                }
                i += 2;
            }
            else if (elem.step == DRAW_STEP_STARTUP_CONTROL) {
                if (draft) {
                    const char* id = elements[i].str.c_str();
                    const auto& value = elements[i+1];
                    const char* label = elements[i+2].str.c_str();
                    switch (value.type) {
                    case DRAW_LIST_ELEM_TYPE_STRING:
                        edits->inputText(id, value.str.c_str(), elements[i+4].i + 1, label);
                        break;
                    case DRAW_LIST_ELEM_TYPE_INT:
                        edits->inputInt(id, value.i, 0, 0, StartupIntRange{elements[i+3].i, elements[i+4].i}, label);
                        break;
                    case DRAW_LIST_ELEM_TYPE_BOOL:
                        edits->checkbox(id, value.b, label);
                        break;
                    default: break;
                    }
                }
                i += 6;
            }
            else if (elem.step == DRAW_STEP_STARTUP_ACTION) {
                const auto label = elements[i+1].str + "###" + elements[i].str;
                if (Button(label.c_str())) { SET_DIFF_VOID(elements[i].str); }
                i += 3;
            }
            else if (elem.step == DRAW_STEP_SLIDER_FLOAT) {
                if (SliderFloat(elements[i].str.c_str(), &elements[i+1].f, elements[i+2].f, elements[i+3].f, (FormatString)elements[i+4].i, elements[i+5].i)) {
                    SET_DIFF_FLOAT(elements[i].str, elements[i+1].f);
                }
                i += 6;
            }
            else if (elem.step == DRAW_STEP_INPUT_TEXT) {
                // Both the initial text and buf_size arrive from the network;
                // bound them to the local buffer instead of trusting the
                // server. Truncate the text to the declared capacity too:
                // ImGui requires the string to be NUL-terminated within
                // buf_size, not just within the backing buffer.
                char tmpBuf[4096];
                int bufSize = std::clamp<int>(elements[i+2].i, 1, (int)sizeof(tmpBuf));
                if (draft) { edits->inputText(elements[i].str.c_str(), elements[i+1].str.c_str(), bufSize); }
                else {
                    snprintf(tmpBuf, bufSize, "%s", elements[i+1].str.c_str());
                    if (InputText(elements[i].str.c_str(), tmpBuf, bufSize, elements[i+3].i & textFlags)) {
                        elements[i+1].str = tmpBuf;
                        SET_DIFF_STRING(elements[i].str, tmpBuf);
                    }
                }
                i += 4;
            }
            else if (elem.step == DRAW_STEP_TEXT) {
                Text(elements[i].str.c_str());
                i++;
            }
            else if (elem.step == DRAW_STEP_TEXT_COLORED) {
                TextColored(ImVec4(elements[i].f, elements[i+1].f, elements[i+2].f, elements[i+3].f), elements[i+4].str.c_str());
                i += 5;
            }
            else if (elem.step == DRAW_STEP_OPEN_POPUP) {
                OpenPopup(elements[i].str.c_str(), elements[i+1].i);
                i += 2;
            }
            else if (elem.step == DRAW_STEP_BEGIN_POPUP) {
                gui::mainWindow.lockWaterfallControls = true;
                const bool open = BeginPopup(elements[i].str.c_str(), elements[i+1].i);
                i += 2;
                if (!open) { skipScope(i, DRAW_STEP_BEGIN_POPUP, DRAW_STEP_END_POPUP); }
            }
            else if (elem.step == DRAW_STEP_END_POPUP) {
                EndPopup();
            }
            else if (elem.step == DRAW_STEP_BEGIN_TABLE) {
                const bool open = BeginTable(elements[i].str.c_str(), elements[i+1].i, elements[i+2].i,
                                             ImVec2(elements[i+3].f, elements[i+4].f), elements[i+5].f);
                i += 6;
                if (!open) { skipScope(i, DRAW_STEP_BEGIN_TABLE, DRAW_STEP_END_TABLE); }
            }
            else if (elem.step == DRAW_STEP_END_TABLE) {
                EndTable();
            }
            else if (elem.step == DRAW_STEP_TABLE_NEXT_ROW) {
                TableNextRow(elements[i].i, elements[i+1].f);
                i += 2;
            }
            else if (elem.step == DRAW_STEP_TABLE_SET_COLUMN_INDEX) {
                TableSetColumnIndex(elements[i].i);
                i++;
            }
            else if (elem.step == DRAW_STEP_SET_NEXT_ITEM_WIDTH) {
                SetNextItemWidth(elements[i].f);
                i++;
            }
            else {
                flog::error("Invalid widget in Drawlist");
            }

            if (disable) { ImGui::EndDisabled(); }
            if (elem.step != DRAW_STEP_FILL_WIDTH) { nextItemFillWidth = false; }
        }
    }

    // Drawlist stuff
    void DrawList::pushStep(DrawStep step, bool forceSync) {
        pushStep(step, forceSync, false);
    }

    void DrawList::pushStep(DrawStep step, bool forceSync, bool applyOnPlay) {
        DrawListElem elem;
        elem.type = DRAW_LIST_ELEM_TYPE_DRAW_STEP;
        elem.step = step;
        elem.forceSync = forceSync;
        elem.applyOnPlay = applyOnPlay;
        elements.push_back(elem);
    }

    void DrawList::pushBool(bool b) {
        DrawListElem elem;
        elem.type = DRAW_LIST_ELEM_TYPE_BOOL;
        elem.b = b;
        elements.push_back(elem);
    }
    
    void DrawList::pushInt(int i) {
        DrawListElem elem;
        elem.type = DRAW_LIST_ELEM_TYPE_INT;
        elem.i = i;
        elements.push_back(elem);
    }
    
    void DrawList::pushFloat(float f) {
        DrawListElem elem;
        elem.type = DRAW_LIST_ELEM_TYPE_FLOAT;
        elem.f = f;
        elements.push_back(elem);
    }

    void DrawList::pushDouble(double d) {
        DrawListElem elem;
        elem.type = DRAW_LIST_ELEM_TYPE_DOUBLE;
        elem.d = d;
        elements.push_back(elem);
    }
    
    void DrawList::pushString(std::string str) {
        DrawListElem elem;
        elem.type = DRAW_LIST_ELEM_TYPE_STRING;
        elem.str = str;
        elements.push_back(elem);
    }

    int DrawList::loadItem(DrawListElem& elem, const uint8_t* data, int len) {
        if (len < 1) { return -1; }

        // Get type
        int i = 0;
        elem.type = (DrawListElemType)data[i++];

        // Read data depending on type. The length checks include the type
        // byte already consumed above (i == 1), so e.g. a DRAW_STEP needs
        // 3 bytes total (type + step + forceSync), not 2 — undersized checks
        // let a truncated, network-supplied drawlist read past the buffer.
        if (elem.type == DRAW_LIST_ELEM_TYPE_DRAW_STEP && len >= 3) {
            elem.step = (DrawStep)data[i++];
            const uint8_t flags = data[i++];
            elem.forceSync = (flags & 1) != 0;
            elem.applyOnPlay = (flags & 2) != 0;
        }
        else if (elem.type == DRAW_LIST_ELEM_TYPE_BOOL && len >= 2) {
            elem.b = data[i++];
        }
        else if (elem.type == DRAW_LIST_ELEM_TYPE_INT && len >= 5) {
            memcpy(&elem.i, &data[i], sizeof(elem.i));
            i += 4;
        }
        else if (elem.type == DRAW_LIST_ELEM_TYPE_FLOAT && len >= 5) {
            memcpy(&elem.f, &data[i], sizeof(elem.f));
            i += 4;
        }
        else if (elem.type == DRAW_LIST_ELEM_TYPE_DOUBLE && len >= 9) {
            memcpy(&elem.d, &data[i], sizeof(elem.d));
            i += (int)sizeof(elem.d);
        }
        else if (elem.type == DRAW_LIST_ELEM_TYPE_STRING && len >= 3) {
            uint16_t slen;
            memcpy(&slen, &data[i], sizeof(slen));
            if (len < slen + 3) { return -1; }
            elem.str = std::string(&data[i + 2], &data[i + 2 + slen]);
            i += slen + 2;
        }
        else {
            return -1;
        }

        return i;
    }
    
    int DrawList::load(const void* data, int len) {
        const auto* buf = static_cast<const uint8_t*>(data);
        elements.clear();
        startupOrder.clear();
        if (len < 0) { return -1; }
        int i = 0;

        // Load all entries
        while (len > 0) {
            // Load entry type
            DrawListElem elem;
            int consumed = loadItem(elem, &buf[i], len);
            if (consumed < 0) { return -1; }
            i += consumed;
            len -= consumed;

            // Add element to list
            elements.push_back(elem);
        }

        // Validate and clear if invalid
        if (!validate()) {
            flog::error("Drawlist validation failed");
            return -1;
        }

        return i;
    }

    int DrawList::storeItem(DrawListElem& elem, void* data, int len) {
        // Check size requirement
        uint8_t* buf = (uint8_t*)data;
        if (len < 1) { return -1; }
        int i = 0;
        len--;

        // Save entry type
        buf[i++] = elem.type;

        // Check type and save data accordingly            
        if (elem.type == DRAW_LIST_ELEM_TYPE_DRAW_STEP && len >= 2) {
            buf[i++] = elem.step;
            // Legacy readers see a nonzero byte and request a normal sync.
            buf[i++] = (elem.forceSync ? 1 : 0) | (elem.applyOnPlay ? 2 : 0);
        }
        else if (elem.type == DRAW_LIST_ELEM_TYPE_BOOL && len >= 1) {
            buf[i++] = elem.b;
        }
        else if (elem.type == DRAW_LIST_ELEM_TYPE_INT && len >= 4) {
            memcpy(&buf[i], &elem.i, sizeof(elem.i));
            i += 4;
        }
        else if (elem.type == DRAW_LIST_ELEM_TYPE_FLOAT && len >= 4) {
            memcpy(&buf[i], &elem.f, sizeof(elem.f));
            i += 4;
        }
        else if (elem.type == DRAW_LIST_ELEM_TYPE_DOUBLE && len >= 8) {
            memcpy(&buf[i], &elem.d, sizeof(elem.d));
            i += (int)sizeof(elem.d);
        }
        else if (elem.type == DRAW_LIST_ELEM_TYPE_STRING) {
            if (elem.str.size() > UINT16_MAX || len < 2 || elem.str.size() > static_cast<size_t>(len - 2)) { return -1; }
            const auto slen = static_cast<uint16_t>(elem.str.size());
            memcpy(&buf[i], &slen, sizeof(slen));
            memcpy(&buf[i + 2], elem.str.c_str(), slen);
            i += slen + 2;
        }
        else {
            return -1;
        }

        return i;
    }

    int DrawList::store(void* data, int len) {
        uint8_t* buf = (uint8_t*)data;
        int i = 0;

        // Iterate through all element and write the data in the buffer
        for (auto& elem : elements) {
            int count = storeItem(elem, &buf[i], len);
            if (count < 0) { return -1; }
            i += count;
            len -= count;
        }

        return i;
    }

    int DrawList::getItemSize(DrawListElem& elem) {
        if (elem.type == DRAW_LIST_ELEM_TYPE_DRAW_STEP) { return 3; }
        else if (elem.type == DRAW_LIST_ELEM_TYPE_BOOL) { return 2; }
        else if (elem.type == DRAW_LIST_ELEM_TYPE_INT) { return 5; }
        else if (elem.type == DRAW_LIST_ELEM_TYPE_FLOAT) { return 5; }
        else if (elem.type == DRAW_LIST_ELEM_TYPE_DOUBLE) { return 9; }
        else if (elem.type == DRAW_LIST_ELEM_TYPE_STRING) { return 3 + elem.str.size(); }
        return -1;
    }

    int DrawList::getSize() {
        int size = 0;

        // Iterate through all element to add up the total size
        for (auto& elem : elements) {
            size += getItemSize(elem);
        }

        return size;
    }

    bool DrawList::checkTypes(int firstId, int n, ...) {
        va_list args;
        va_start(args, n);

        // Check if enough elements are left
        if (firstId + n > elements.size()) {
            va_end(args);
            return false;
        }

        // Check the type of each element
        for (int i = 0; i < n; i++) {
            if (va_arg(args, int) != (int)elements[firstId + i].type) {
                va_end(args);
                return false;
            }
        }

        va_end(args);
        return true;
    }

    #define VALIDATE_WIDGET(n, ws, ...)     if (step == ws) { if (!checkTypes(i, n, __VA_ARGS__)) { return false; }; i += n; }
    #define E_VALIDATE_WIDGET(n, ws, ...)   else VALIDATE_WIDGET(n, ws, __VA_ARGS__)

    static bool validFloatInputFormat(const std::string& format) {
        if (format.size() < 2 || format.size() > 5 || format.front() != '%' ||
            std::string_view("fFeEgG").find(format.back()) == std::string_view::npos) { return false; }
        if (format.size() == 2) { return true; }
        if (format[1] != '.' || format.size() < 4) { return false; }
        int precision = 0;
        const auto end = format.data() + format.size() - 1;
        const auto parsed = std::from_chars(format.data() + 2, end, precision);
        return parsed.ec == std::errc{} && parsed.ptr == end && precision >= 0 && precision <= 12;
    }

    bool DrawList::validate() {
        int count = elements.size();
        struct Scope { DrawStep close; int columns = 0; };
        std::vector<Scope> scopes;
        std::vector<StartupEntry> typedControls;
        startupOrder.clear();
        startupActions.clear();
        for (int i = 0; i < count;) {
            const int offset = i;
            if (elements[i].type != DRAW_LIST_ELEM_TYPE_DRAW_STEP) { return false; }
            DrawStep step = elements[i++].step;

            VALIDATE_WIDGET(4, DRAW_STEP_COMBO, DRAW_LIST_ELEM_TYPE_STRING, DRAW_LIST_ELEM_TYPE_INT, DRAW_LIST_ELEM_TYPE_STRING, DRAW_LIST_ELEM_TYPE_INT)
            
            E_VALIDATE_WIDGET(3, DRAW_STEP_BUTTON, DRAW_LIST_ELEM_TYPE_STRING, DRAW_LIST_ELEM_TYPE_FLOAT, DRAW_LIST_ELEM_TYPE_FLOAT)
            
            E_VALIDATE_WIDGET(3, DRAW_STEP_COLUMNS, DRAW_LIST_ELEM_TYPE_INT, DRAW_LIST_ELEM_TYPE_STRING, DRAW_LIST_ELEM_TYPE_BOOL)
            
            E_VALIDATE_WIDGET(2, DRAW_STEP_RADIO_BUTTON, DRAW_LIST_ELEM_TYPE_STRING, DRAW_LIST_ELEM_TYPE_BOOL)
           
            E_VALIDATE_WIDGET(1, DRAW_STEP_LEFT_LABEL, DRAW_LIST_ELEM_TYPE_STRING)
            
            E_VALIDATE_WIDGET(6, DRAW_STEP_SLIDER_INT, DRAW_LIST_ELEM_TYPE_STRING, DRAW_LIST_ELEM_TYPE_INT, DRAW_LIST_ELEM_TYPE_INT,
                                                        DRAW_LIST_ELEM_TYPE_INT, DRAW_LIST_ELEM_TYPE_INT, DRAW_LIST_ELEM_TYPE_INT)
            
            E_VALIDATE_WIDGET(6, DRAW_STEP_SLIDER_FLOAT_WITH_STEPS, DRAW_LIST_ELEM_TYPE_STRING, DRAW_LIST_ELEM_TYPE_FLOAT, DRAW_LIST_ELEM_TYPE_FLOAT,
                                                        DRAW_LIST_ELEM_TYPE_FLOAT, DRAW_LIST_ELEM_TYPE_FLOAT, DRAW_LIST_ELEM_TYPE_INT)
            
            E_VALIDATE_WIDGET(5, DRAW_STEP_INPUT_INT, DRAW_LIST_ELEM_TYPE_STRING, DRAW_LIST_ELEM_TYPE_INT, DRAW_LIST_ELEM_TYPE_INT,
                                                        DRAW_LIST_ELEM_TYPE_INT, DRAW_LIST_ELEM_TYPE_INT)

            else if (step == DRAW_STEP_BOUNDED_STARTUP_INT) {
                if (!checkTypes(i, 6, DRAW_LIST_ELEM_TYPE_STRING, DRAW_LIST_ELEM_TYPE_INT, DRAW_LIST_ELEM_TYPE_INT,
                               DRAW_LIST_ELEM_TYPE_INT, DRAW_LIST_ELEM_TYPE_INT, DRAW_LIST_ELEM_TYPE_INT) ||
                    elements[i+4].i < 0 || elements[i+4].i > elements[i+5].i) {
                    return false;
                }
                i += 6;
            }

            else if (step == DRAW_STEP_STARTUP_CONTROL) {
                if (i + 6 > count || elements[i].type != DRAW_LIST_ELEM_TYPE_STRING ||
                    !checkTypes(i + 2, 4, DRAW_LIST_ELEM_TYPE_STRING, DRAW_LIST_ELEM_TYPE_INT,
                                DRAW_LIST_ELEM_TYPE_INT, DRAW_LIST_ELEM_TYPE_STRING) ||
                    !elements[offset].applyOnPlay || typedControls.size() >= 32) { return false; }
                const auto& id = elements[i].str;
                const auto& value = elements[i+1];
                const auto& label = elements[i+2].str;
                const int min = elements[i+3].i;
                const int max = elements[i+4].i;
                const auto& keys = elements[i+5].str;
                if (id.empty() || id.size() > 64 || id.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789._-") != std::string::npos ||
                    label.empty() || label.size() > 128 || label.find("##") != std::string::npos || label.find('\0') != std::string::npos ||
                    keys.size() > 2048 || (!keys.empty() && keys.back() != '\0') ||
                    std::any_of(typedControls.begin(), typedControls.end(), [&](const StartupEntry& entry) {
                        return elements[entry.offset + 1].str == id;
                    })) { return false; }
                if (value.type == DRAW_LIST_ELEM_TYPE_STRING) {
                    if (max < 1 || max > 4095 || value.str.size() > static_cast<size_t>(max) ||
                        value.str.find('\0') != std::string::npos) { return false; }
                }
                else if (value.type == DRAW_LIST_ELEM_TYPE_INT) {
                    if (min < 0 || min > max) { return false; }
                }
                else if (value.type != DRAW_LIST_ELEM_TYPE_BOOL) { return false; }
                auto& prerequisites = typedControls.emplace_back(StartupEntry{static_cast<size_t>(offset), {}}).prerequisites;
                for (size_t at = 0; at < keys.size();) {
                    const auto end = keys.find('\0', at);
                    prerequisites.push_back(keys.substr(at, end - at));
                    at = end + 1;
                }
                i += 6;
            }

            else if (step == DRAW_STEP_STARTUP_ACTION) {
                if (!checkTypes(i, 3, DRAW_LIST_ELEM_TYPE_STRING, DRAW_LIST_ELEM_TYPE_STRING, DRAW_LIST_ELEM_TYPE_STRING) ||
                    !elements[offset].forceSync || startupActions.size() >= 32) { return false; }
                const auto& id = elements[i].str;
                const auto& label = elements[i+1].str;
                const auto& keys = elements[i+2].str;
                if (id.empty() || id.size() > 64 || id.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789._-") != std::string::npos ||
                    label.empty() || label.size() > 128 || label.find("##") != std::string::npos || label.find('\0') != std::string::npos ||
                    keys.size() > 2048 || (!keys.empty() && keys.back() != '\0')) { return false; }
                auto [action, inserted] = startupActions.try_emplace(id);
                if (!inserted) { return false; }
                for (size_t at = 0; at < keys.size();) {
                    const auto end = keys.find('\0', at);
                    action->second.push_back(keys.substr(at, end - at));
                    at = end + 1;
                }
                i += 3;
            }

            E_VALIDATE_WIDGET(6, DRAW_STEP_INPUT_FLOAT, DRAW_LIST_ELEM_TYPE_STRING, DRAW_LIST_ELEM_TYPE_FLOAT, DRAW_LIST_ELEM_TYPE_FLOAT,
                                                        DRAW_LIST_ELEM_TYPE_FLOAT, DRAW_LIST_ELEM_TYPE_STRING, DRAW_LIST_ELEM_TYPE_INT)

            E_VALIDATE_WIDGET(6, DRAW_STEP_INPUT_DOUBLE, DRAW_LIST_ELEM_TYPE_STRING, DRAW_LIST_ELEM_TYPE_DOUBLE, DRAW_LIST_ELEM_TYPE_DOUBLE,
                                                        DRAW_LIST_ELEM_TYPE_DOUBLE, DRAW_LIST_ELEM_TYPE_STRING, DRAW_LIST_ELEM_TYPE_INT)
            
            E_VALIDATE_WIDGET(2, DRAW_STEP_CHECKBOX, DRAW_LIST_ELEM_TYPE_STRING, DRAW_LIST_ELEM_TYPE_BOOL)
            
            E_VALIDATE_WIDGET(6, DRAW_STEP_SLIDER_FLOAT, DRAW_LIST_ELEM_TYPE_STRING, DRAW_LIST_ELEM_TYPE_FLOAT, DRAW_LIST_ELEM_TYPE_FLOAT,
                                                        DRAW_LIST_ELEM_TYPE_FLOAT, DRAW_LIST_ELEM_TYPE_INT, DRAW_LIST_ELEM_TYPE_INT)
            
            E_VALIDATE_WIDGET(4, DRAW_STEP_INPUT_TEXT, DRAW_LIST_ELEM_TYPE_STRING, DRAW_LIST_ELEM_TYPE_STRING, DRAW_LIST_ELEM_TYPE_INT, DRAW_LIST_ELEM_TYPE_INT)
            
            E_VALIDATE_WIDGET(1, DRAW_STEP_TEXT, DRAW_LIST_ELEM_TYPE_STRING)
            
            E_VALIDATE_WIDGET(5, DRAW_STEP_TEXT_COLORED, DRAW_LIST_ELEM_TYPE_FLOAT, DRAW_LIST_ELEM_TYPE_FLOAT, DRAW_LIST_ELEM_TYPE_FLOAT,
                                                DRAW_LIST_ELEM_TYPE_FLOAT, DRAW_LIST_ELEM_TYPE_STRING)
            
            E_VALIDATE_WIDGET(2, DRAW_STEP_OPEN_POPUP, DRAW_LIST_ELEM_TYPE_STRING, DRAW_LIST_ELEM_TYPE_INT)
           
            E_VALIDATE_WIDGET(2, DRAW_STEP_BEGIN_POPUP, DRAW_LIST_ELEM_TYPE_STRING, DRAW_LIST_ELEM_TYPE_INT)
            
            E_VALIDATE_WIDGET(6, DRAW_STEP_BEGIN_TABLE, DRAW_LIST_ELEM_TYPE_STRING, DRAW_LIST_ELEM_TYPE_INT, DRAW_LIST_ELEM_TYPE_INT,
                                                        DRAW_LIST_ELEM_TYPE_FLOAT, DRAW_LIST_ELEM_TYPE_FLOAT, DRAW_LIST_ELEM_TYPE_FLOAT)
            E_VALIDATE_WIDGET(2, DRAW_STEP_TABLE_NEXT_ROW, DRAW_LIST_ELEM_TYPE_INT, DRAW_LIST_ELEM_TYPE_FLOAT)

            E_VALIDATE_WIDGET(1, DRAW_STEP_TABLE_SET_COLUMN_INDEX, DRAW_LIST_ELEM_TYPE_INT)

            E_VALIDATE_WIDGET(1, DRAW_STEP_SET_NEXT_ITEM_WIDTH, DRAW_LIST_ELEM_TYPE_FLOAT)

            else if (step != DRAW_STEP_FILL_WIDTH && step != DRAW_STEP_SAME_LINE &&
                     step != DRAW_STEP_BEGIN_DISABLED && step != DRAW_STEP_END_DISABLED &&
                     step != DRAW_STEP_NEXT_COLUMN && step != DRAW_STEP_BEGIN_GROUP && step != DRAW_STEP_END_GROUP &&
                     step != DRAW_STEP_END_POPUP && step != DRAW_STEP_END_TABLE && step != DRAW_STEP_SEPARATOR) {
                return false;
            }

            if (isStartupStep(elements[offset]) && step != DRAW_STEP_STARTUP_CONTROL) {
                startupOrder.push_back({static_cast<size_t>(offset), {}});
            }
            const int arg = offset + 1;
            switch (step) {
            case DRAW_STEP_BEGIN_DISABLED: scopes.push_back({DRAW_STEP_END_DISABLED}); break;
            case DRAW_STEP_BEGIN_GROUP: scopes.push_back({DRAW_STEP_END_GROUP}); break;
            case DRAW_STEP_BEGIN_POPUP: scopes.push_back({DRAW_STEP_END_POPUP}); break;
            case DRAW_STEP_BEGIN_TABLE:
                if (elements[arg+1].i < 1 || elements[arg+1].i >= IMGUI_TABLE_MAX_COLUMNS) { return false; }
                scopes.push_back({DRAW_STEP_END_TABLE, elements[arg+1].i});
                break;
            case DRAW_STEP_END_DISABLED:
            case DRAW_STEP_END_GROUP:
            case DRAW_STEP_END_POPUP:
            case DRAW_STEP_END_TABLE:
                if (scopes.empty() || scopes.back().close != step) { return false; }
                scopes.pop_back();
                break;
            case DRAW_STEP_TABLE_NEXT_ROW:
            case DRAW_STEP_TABLE_SET_COLUMN_INDEX: {
                const auto table = std::find_if(scopes.rbegin(), scopes.rend(), [](const Scope& scope) { return scope.columns > 0; });
                if (table == scopes.rend()) { return false; }
                if (step == DRAW_STEP_TABLE_SET_COLUMN_INDEX && (elements[arg].i < 0 || elements[arg].i >= table->columns)) {
                    return false;
                }
                break;
            }
            case DRAW_STEP_SLIDER_INT:
            case DRAW_STEP_SLIDER_FLOAT:
                if (elements[arg+4].i < FMT_STR_NONE || elements[arg+4].i > FMT_STR_FLOAT_DB_THREE_DECIMAL) { return false; }
                break;
            case DRAW_STEP_SLIDER_FLOAT_WITH_STEPS:
                if (elements[arg+5].i < FMT_STR_NONE || elements[arg+5].i > FMT_STR_FLOAT_DB_THREE_DECIMAL) { return false; }
                break;
            case DRAW_STEP_INPUT_FLOAT:
            case DRAW_STEP_INPUT_DOUBLE:
                if (!validFloatInputFormat(elements[arg+4].str)) { return false; }
                break;
            case DRAW_STEP_COLUMNS:
                if (elements[arg].i < 1 || elements[arg].i >= IMGUI_TABLE_MAX_COLUMNS) { return false; }
                break;
            case DRAW_STEP_COMBO:
                if (!elements[arg+2].str.empty() && elements[arg+2].str.back() != '\0') { return false; }
                break;
            default: break;
            }
            if (scopes.size() > 32) { return false; }
            for (int j = arg; j < i; ++j) {
                if ((elements[j].type == DRAW_LIST_ELEM_TYPE_FLOAT && !std::isfinite(elements[j].f)) ||
                    (elements[j].type == DRAW_LIST_ELEM_TYPE_DOUBLE && !std::isfinite(elements[j].d))) { return false; }
            }
        }

        // Keep dependency order independent of the order in which the
        // module presents its fields. A missing dependency or cycle stalls it.
        const auto firstTyped = startupOrder.size();
        while (!typedControls.empty()) {
            const auto next = std::find_if(typedControls.begin(), typedControls.end(), [&](const StartupEntry& entry) {
                return std::all_of(entry.prerequisites.begin(), entry.prerequisites.end(), [&](const std::string& id) {
                    return std::any_of(startupOrder.begin() + firstTyped, startupOrder.end(), [&](const StartupEntry& preceding) {
                        return elements[preceding.offset + 1].str == id;
                    });
                });
            });
            if (next == typedControls.end()) { return false; }
            startupOrder.push_back(std::move(*next));
            typedControls.erase(next);
        }
        for (auto& [id, prerequisites] : startupActions) {
            if (startupValue(id)) { return false; }
            for (const auto& key : prerequisites) {
                if (!isTypedStartupControl(key)) { return false; }
            }
            // Include any prerequisites of the action's own controls.
            for (auto entry = startupOrder.rbegin(); entry != startupOrder.rend(); ++entry) {
                const auto& key = elements[entry->offset + 1].str;
                if (std::find(prerequisites.begin(), prerequisites.end(), key) != prerequisites.end()) {
                    for (const auto& earlier : entry->prerequisites) {
                        if (std::find(prerequisites.begin(), prerequisites.end(), earlier) == prerequisites.end()) {
                            prerequisites.push_back(earlier);
                        }
                    }
                }
            }
        }
        return scopes.empty();
    }

    // Signaling functions
    void ForceSync() {
        forceSyncForNext = true;
    }

    // Format functions
    void FillWidth() {
        if (!serverMode) {
            nextItemFillWidth = true;
            ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x);
            return;
        }
        if (rdl) { rdl->pushStep(DRAW_STEP_FILL_WIDTH, false); }
    }

    void SameLine() {
        if (!serverMode) { ImGui::SameLine(); return; }
        if (rdl) { rdl->pushStep(DRAW_STEP_SAME_LINE, false); }
    }

    void BeginDisabled() {
        if (!serverMode) { style::beginDisabled(); return; }
        ++disabledDepth;
        if (rdl) { rdl->pushStep(DRAW_STEP_BEGIN_DISABLED, false); }
    }

    void EndDisabled() {
        if (!serverMode) { style::endDisabled(); return; }
        if (disabledDepth > 0) { --disabledDepth; }
        if (rdl) { rdl->pushStep(DRAW_STEP_END_DISABLED, false); }
    }

    void Separator() {
        if (!serverMode) { ImGui::Separator(); return; }
        if (rdl) { rdl->pushStep(DRAW_STEP_SEPARATOR, false); }
    }


    // Widget functions
    bool Combo(const char *label, int *current_item, const char *items_separated_by_zeros, int popup_max_height_in_items) {
        nextItemFillWidth = false;
        if (!serverMode) { return ImGui::Combo(label, current_item, items_separated_by_zeros, popup_max_height_in_items); }
        if (rdl) {
            rdl->pushStep(DRAW_STEP_COMBO, forceSyncForNext);
            rdl->pushString(label);
            rdl->pushInt(*current_item);
            rdl->pushString(ImStrToString(items_separated_by_zeros));
            rdl->pushInt(popup_max_height_in_items);
            forceSyncForNext = false;
        }
        if (diffMatches(label) && diffValue.type == DRAW_LIST_ELEM_TYPE_INT) {
            *current_item = diffValue.i;
            return true;
        }
        return false;
    }

    bool Button(const char *label, ImVec2 size) {
        if (!serverMode) {
            if (nextItemFillWidth) {
                nextItemFillWidth = false;
                size.x = ImGui::GetContentRegionAvail().x;
            }
            return ImGui::Button(label, size);
        }
        if (rdl) {
            rdl->pushStep(DRAW_STEP_BUTTON, forceSyncForNext);
            rdl->pushString(label);
            rdl->pushFloat(size.x);
            rdl->pushFloat(size.y);
            forceSyncForNext = false;
        }
        return diffMatches(label);
    }

    void Columns(int count, const char *id, bool border) {
        if (!serverMode) { ImGui::Columns(count, id, border); return; }
        if (rdl) {
            rdl->pushStep(DRAW_STEP_COLUMNS, forceSyncForNext);
            rdl->pushInt(count);
            rdl->pushString(id);
            rdl->pushBool(border);
            forceSyncForNext = false;
        }
    }
    
    void NextColumn() {
        if (!serverMode) { ImGui::NextColumn(); return; }
        if (rdl) { rdl->pushStep(DRAW_STEP_NEXT_COLUMN, false); }
    }
    
    bool RadioButton(const char *label, bool active) {
        if (!serverMode) { return ImGui::RadioButton(label, active); }
        if (rdl) {
            rdl->pushStep(DRAW_STEP_RADIO_BUTTON, forceSyncForNext);
            rdl->pushString(label);
            rdl->pushBool(active);
            forceSyncForNext = false;
        }
        return diffMatches(label);
    }
    
    void BeginGroup() {
        if (!serverMode) { ImGui::BeginGroup(); return; }
        if (rdl) { rdl->pushStep(DRAW_STEP_BEGIN_GROUP, false); }
    }
    
    void EndGroup() {
        if (!serverMode) { ImGui::EndGroup(); return; }
        if (rdl) { rdl->pushStep(DRAW_STEP_END_GROUP, false); }
    }
    
    void LeftLabel(const char *text) {
        if (!serverMode) { ImGui::LeftLabel(text); return; }
        if (rdl) {
            rdl->pushStep(DRAW_STEP_LEFT_LABEL, forceSyncForNext);
            rdl->pushString(text);
            forceSyncForNext = false;
        }
    }
    
    bool SliderInt(const char *label, int *v, int v_min, int v_max, FormatString format, ImGuiSliderFlags flags) {
        nextItemFillWidth = false;
        if (!serverMode) { return ImGui::SliderInt(label, v, v_min, v_max, fmtStr[format], flags); }
        if (rdl) {
            rdl->pushStep(DRAW_STEP_SLIDER_INT, forceSyncForNext);
            rdl->pushString(label);
            rdl->pushInt(*v);
            rdl->pushInt(v_min);
            rdl->pushInt(v_max);
            rdl->pushInt(format);
            rdl->pushInt(flags);
            forceSyncForNext = false;
        }
        if (diffMatches(label) && diffValue.type == DRAW_LIST_ELEM_TYPE_INT) {
            *v = diffValue.i;
            return true;
        }
        return false;
    }

    bool SliderFloatWithSteps(const char *label, float *v, float v_min, float v_max, float v_step, FormatString display_format) {
        nextItemFillWidth = false;
        if (!serverMode) { return ImGui::SliderFloatWithSteps(label, v, v_min, v_max, v_step, fmtStr[display_format]); }
        if (rdl) {
            rdl->pushStep(DRAW_STEP_SLIDER_FLOAT_WITH_STEPS, forceSyncForNext);
            rdl->pushString(label);
            rdl->pushFloat(*v);
            rdl->pushFloat(v_min);
            rdl->pushFloat(v_max);
            rdl->pushFloat(v_step);
            rdl->pushInt(display_format);
            forceSyncForNext = false;
        }
        if (diffMatches(label) && diffValue.type == DRAW_LIST_ELEM_TYPE_FLOAT) {
            *v = diffValue.f;
            return true;
        }
        return false;
    }

    static bool inputInt(const char *label, int *v, int step, int step_fast, ImGuiInputTextFlags flags, bool applyOnPlay,
                         std::optional<StartupIntRange> range = std::nullopt) {
        nextItemFillWidth = false;
        if (!serverMode) { return ImGui::InputInt(label, v, step, step_fast, flags); }
        if (rdl) {
            const bool bounded = recordBoundedStartupInts && range.has_value();
            rdl->pushStep(bounded ? DRAW_STEP_BOUNDED_STARTUP_INT : DRAW_STEP_INPUT_INT,
                          forceSyncForNext || applyOnPlay, applyOnPlay);
            rdl->pushString(label);
            rdl->pushInt(*v);
            rdl->pushInt(step);
            rdl->pushInt(step_fast);
            if (bounded) {
                rdl->pushInt(range->min);
                rdl->pushInt(range->max);
            }
            else { rdl->pushInt(flags); }
            forceSyncForNext = false;
        }
        if (diffMatches(label) && diffValue.type == DRAW_LIST_ELEM_TYPE_INT) {
            *v = diffValue.i;
            return true;
        }
        return false;
    }

    bool InputInt(const char* label, int* value, int step, int stepFast, ImGuiInputTextFlags flags) {
        return inputInt(label, value, step, stepFast, flags, false);
    }

    bool InputIntOnPlay(const char* label, int* value, int step, int stepFast, StartupEdits& edits,
                        std::optional<StartupIntRange> range) {
        if (serverMode) { return inputInt(label, value, step, stepFast, 0, true, range); }
        nextItemFillWidth = false;
        edits.inputInt(label, *value, step, stepFast, range);
        return false;
    }

    bool InputFloat(const char *label, float *v, float step, float step_fast, const char *format, ImGuiInputTextFlags flags) {
        nextItemFillWidth = false;
        if (!serverMode) { return ImGui::InputFloat(label, v, step, step_fast, format, flags); }
        if (rdl) {
            rdl->pushStep(DRAW_STEP_INPUT_FLOAT, forceSyncForNext);
            rdl->pushString(label);
            rdl->pushFloat(*v);
            rdl->pushFloat(step);
            rdl->pushFloat(step_fast);
            rdl->pushString(format);
            rdl->pushInt(flags);
            forceSyncForNext = false;
        }
        if (diffMatches(label) && diffValue.type == DRAW_LIST_ELEM_TYPE_FLOAT) {
            *v = diffValue.f;
            return true;
        }
        return false;
    }

    bool InputDouble(const char *label, double *v, double step, double step_fast, const char *format, ImGuiInputTextFlags flags) {
        nextItemFillWidth = false;
        if (!serverMode) { return ImGui::InputDouble(label, v, step, step_fast, format, flags); }
        if (rdl) {
            rdl->pushStep(DRAW_STEP_INPUT_DOUBLE, forceSyncForNext);
            rdl->pushString(label);
            rdl->pushDouble(*v);
            rdl->pushDouble(step);
            rdl->pushDouble(step_fast);
            rdl->pushString(format);
            rdl->pushInt(flags);
            forceSyncForNext = false;
        }
        if (diffMatches(label) && diffValue.type == DRAW_LIST_ELEM_TYPE_DOUBLE) {
            *v = diffValue.d;
            return true;
        }
        return false;
    }
    
    static bool checkbox(const char *label, bool *v, bool applyOnPlay) {
        if (!serverMode) { return ImGui::Checkbox(label, v); }
        if (rdl) {
            rdl->pushStep(DRAW_STEP_CHECKBOX, forceSyncForNext || applyOnPlay, applyOnPlay);
            rdl->pushString(label);
            rdl->pushBool(*v);
            forceSyncForNext = false;
        }
        if (diffMatches(label) && diffValue.type == DRAW_LIST_ELEM_TYPE_BOOL) {
            *v = diffValue.b;
            return true;
        }
        return false;
    }

    bool Checkbox(const char* label, bool* value) {
        return checkbox(label, value, false);
    }

    bool CheckboxOnPlay(const char* label, bool* value, StartupEdits& edits) {
        if (serverMode) { return checkbox(label, value, true); }
        nextItemFillWidth = false;
        edits.checkbox(label, *value);
        return false;
    }

    bool SliderFloat(const char *label, float *v, float v_min, float v_max, FormatString format, ImGuiSliderFlags flags) {
        nextItemFillWidth = false;
        if (!serverMode) { return ImGui::SliderFloat(label, v, v_min, v_max, fmtStr[format], flags); }
        if (rdl) {
            rdl->pushStep(DRAW_STEP_SLIDER_FLOAT, forceSyncForNext);
            rdl->pushString(label);
            rdl->pushFloat(*v);
            rdl->pushFloat(v_min);
            rdl->pushFloat(v_max);
            rdl->pushInt(format);
            rdl->pushInt(flags);
            forceSyncForNext = false;
        }
        if (diffMatches(label) && diffValue.type == DRAW_LIST_ELEM_TYPE_FLOAT) {
            *v = diffValue.f;
            return true;
        }
        return false;
    }

    static bool inputText(const char *label, char *buf, size_t buf_size, ImGuiInputTextFlags flags, bool applyOnPlay) {
        nextItemFillWidth = false;
        if (!serverMode) { return ImGui::InputText(label, buf, buf_size, flags); }
        if (rdl) {
            rdl->pushStep(DRAW_STEP_INPUT_TEXT, forceSyncForNext || applyOnPlay, applyOnPlay);
            rdl->pushString(label);
            rdl->pushString(buf);
            rdl->pushInt(buf_size);
            rdl->pushInt(flags);
            forceSyncForNext = false;
        }
        // Strict '<': the terminator must fit too. A remote value of exactly
        // buf_size characters would otherwise overflow the caller's buffer.
        if (diffMatches(label) && diffValue.type == DRAW_LIST_ELEM_TYPE_STRING && diffValue.str.size() < buf_size) {
            strcpy(buf, diffValue.str.c_str());
            return true;
        }
        return false;
    }

    bool InputText(const char* label, char* buffer, size_t capacity, ImGuiInputTextFlags flags) {
        return inputText(label, buffer, capacity, flags, false);
    }

    bool InputTextOnPlay(const char* label, char* value, size_t capacity, StartupEdits& edits) {
        if (serverMode) { return inputText(label, value, capacity, 0, true); }
        nextItemFillWidth = false;
        edits.inputText(label, value, capacity);
        return false;
    }

    void Text(const char* str) {
        if (!serverMode) { ImGui::TextUnformatted(str); return; }
        if (rdl) {
            rdl->pushStep(DRAW_STEP_TEXT, false);
            rdl->pushString(str);
        }
    }

    void TextColored(const ImVec4 &col, const char *str) {
        if (!serverMode) { ImGui::TextColored(col, "%s", str); return; }
        if (rdl) {
            rdl->pushStep(DRAW_STEP_TEXT_COLORED, false);
            rdl->pushFloat(col.x);
            rdl->pushFloat(col.y);
            rdl->pushFloat(col.z);
            rdl->pushFloat(col.w);
            rdl->pushString(str);
        }
    }

    // Formatting variants: format into a local buffer, then defer to the
    // verbatim forms so both the local ImGui path and the server record path
    // see the already-formatted string.
    void TextF(const char* fmt, ...) {
        char buf[1024];
        va_list args;
        va_start(args, fmt);
        vsnprintf(buf, sizeof(buf), fmt, args);
        va_end(args);
        Text(buf);
    }

    void TextColoredF(const ImVec4 &col, const char *fmt, ...) {
        char buf[1024];
        va_list args;
        va_start(args, fmt);
        vsnprintf(buf, sizeof(buf), fmt, args);
        va_end(args);
        TextColored(col, buf);
    }

    void LeftLabelF(const char* fmt, ...) {
        char buf[1024];
        va_list args;
        va_start(args, fmt);
        vsnprintf(buf, sizeof(buf), fmt, args);
        va_end(args);
        LeftLabel(buf);
    }

    void OpenPopup(const char *str_id, ImGuiPopupFlags popup_flags) {
        if (!serverMode) { ImGui::OpenPopup(str_id, popup_flags); return; }
        if (rdl) {
            rdl->pushStep(DRAW_STEP_OPEN_POPUP, false);
            rdl->pushString(str_id);
            rdl->pushInt(popup_flags);
        }
    }

    bool BeginPopup(const char *str_id, ImGuiWindowFlags flags) {
        if (!serverMode) { return ImGui::BeginPopup(str_id, flags | ImGuiWindowFlags_NoMove); }
        if (rdl) {
            rdl->pushStep(DRAW_STEP_BEGIN_POPUP, false);
            rdl->pushString(str_id);
            rdl->pushInt(flags);
        }
        return true;
    }

    void EndPopup() {
        if (!serverMode) { ImGui::EndPopup(); return; }
        if (rdl) {
            rdl->pushStep(DRAW_STEP_END_POPUP, false);
        }
    }

    bool BeginTable(const char *str_id, int column, ImGuiTableFlags flags, const ImVec2 &outer_size, float inner_width) {
        if (!serverMode) { return ImGui::BeginTable(str_id, column, flags, outer_size, inner_width); }
        if (rdl) {
            rdl->pushStep(DRAW_STEP_BEGIN_TABLE, false);
            rdl->pushString(str_id);
            rdl->pushInt(column);
            rdl->pushInt(flags);
            rdl->pushFloat(outer_size.x);
            rdl->pushFloat(outer_size.y);
            rdl->pushFloat(inner_width);
        }
        return true;
    }

    void EndTable() {
        if (!serverMode) { ImGui::EndTable(); return; }
        if (rdl) {
            rdl->pushStep(DRAW_STEP_END_TABLE, false);
        }
    }

    void TableNextRow(ImGuiTableRowFlags row_flags, float min_row_height) {
        if (!serverMode) { ImGui::TableNextRow(row_flags, min_row_height); return; }
        if (rdl) {
            rdl->pushStep(DRAW_STEP_TABLE_NEXT_ROW, false);
            rdl->pushInt(row_flags);
            rdl->pushFloat(min_row_height);
        }
    }

    void TableSetColumnIndex(int column_n) {
        if (!serverMode) { ImGui::TableSetColumnIndex(column_n); return; }
        if (rdl) {
            rdl->pushStep(DRAW_STEP_TABLE_SET_COLUMN_INDEX, false);
            rdl->pushInt(column_n);
        }
    }
    
    void SetNextItemWidth(float item_width) {
        if (!serverMode) { ImGui::SetNextItemWidth(item_width); return; }
        if (rdl) {
            rdl->pushStep(DRAW_STEP_SET_NEXT_ITEM_WIDTH, false);
            rdl->pushFloat(item_width);
        }
    }

    // Config configs
    void ForceSyncForNext() {
        forceSyncForNext = true;
    }
}
