#pragma once
#include <stdint.h>
#include <imgui.h>
#include <string>
#include <vector>
#include <map>
#include <optional>
#include <signal_path/source_controls.h>

// printf-style format checking for the *F formatting functions.
// MSVC has no equivalent attribute for plain variadics; expands to nothing there.
#if defined(__GNUC__) || defined(__clang__)
#define SMGUI_PRINTF(fmtIdx, vaIdx) __attribute__((format(printf, fmtIdx, vaIdx)))
#else
#define SMGUI_PRINTF(fmtIdx, vaIdx)
#endif

namespace SmGui {
    enum DrawStep {
        // Format calls
        DRAW_STEP_FILL_WIDTH = 0x00,
        DRAW_STEP_SAME_LINE,
        DRAW_STEP_BEGIN_DISABLED,
        DRAW_STEP_END_DISABLED,        
        
        // Widget calls
        DRAW_STEP_COMBO = 0x80,
        DRAW_STEP_BUTTON,
        DRAW_STEP_COLUMNS,
        DRAW_STEP_NEXT_COLUMN,
        DRAW_STEP_RADIO_BUTTON,
        DRAW_STEP_BEGIN_GROUP,
        DRAW_STEP_END_GROUP,
        DRAW_STEP_LEFT_LABEL,
        DRAW_STEP_SLIDER_INT,
        DRAW_STEP_SLIDER_FLOAT_WITH_STEPS,
        DRAW_STEP_INPUT_INT,
        DRAW_STEP_CHECKBOX,
        DRAW_STEP_SLIDER_FLOAT,
        DRAW_STEP_INPUT_TEXT,
        DRAW_STEP_TEXT,
        DRAW_STEP_TEXT_COLORED,
        DRAW_STEP_OPEN_POPUP,
        DRAW_STEP_BEGIN_POPUP,
        DRAW_STEP_END_POPUP,
        DRAW_STEP_BEGIN_TABLE,
        DRAW_STEP_END_TABLE,
        DRAW_STEP_TABLE_NEXT_ROW,
        DRAW_STEP_TABLE_SET_COLUMN_INDEX,
        DRAW_STEP_SET_NEXT_ITEM_WIDTH,
        // Appended after the original set to keep prior opcode values stable
        // across server/client versions.
        DRAW_STEP_SEPARATOR,
        DRAW_STEP_INPUT_FLOAT,
        DRAW_STEP_INPUT_DOUBLE,
        DRAW_STEP_BOUNDED_STARTUP_INT,
        DRAW_STEP_STARTUP_CONTROL,
        DRAW_STEP_STARTUP_ACTION
    };

    enum DrawListElemType {
        DRAW_LIST_ELEM_TYPE_DRAW_STEP,
        DRAW_LIST_ELEM_TYPE_BOOL,
        DRAW_LIST_ELEM_TYPE_INT,
        DRAW_LIST_ELEM_TYPE_FLOAT,
        DRAW_LIST_ELEM_TYPE_STRING,
        DRAW_LIST_ELEM_TYPE_DOUBLE,
    };

    struct DrawListElem {
        DrawListElemType type;
        DrawStep step;
        bool forceSync;
        bool applyOnPlay = false;
        // Exactly one scalar payload is live per element, selected by `type`.
        // They are mutually exclusive, so overlay them in a union to avoid
        // carrying all four in every element. `str` stays a separate member:
        // std::string is non-trivial and can't share the union without manual
        // lifetime management.
        union {
            bool b;
            int i;
            float f;
            double d;
        };
        std::string str;
    };

    enum FormatString {
        FMT_STR_NONE,
        FMT_STR_INT_DEFAULT,
        FMT_STR_INT_DB,
        FMT_STR_FLOAT_DEFAULT,
        FMT_STR_FLOAT_NO_DECIMAL,
        FMT_STR_FLOAT_ONE_DECIMAL,
        FMT_STR_FLOAT_TWO_DECIMAL,
        FMT_STR_FLOAT_THREE_DECIMAL,
        FMT_STR_FLOAT_DB_NO_DECIMAL,
        FMT_STR_FLOAT_DB_ONE_DECIMAL,
        FMT_STR_FLOAT_DB_TWO_DECIMAL,
        FMT_STR_FLOAT_DB_THREE_DECIMAL
    };

    extern std::map<FormatString, const char*> fmtStr;

    std::string ImStrToString(const char* imstr);

    class DrawList;

    struct StartupChange {
        std::string id;
        DrawListElem value;
    };

    struct StartupIntRange {
        int min;
        int max;
    };

    // Text drafts survive keyboard focus and incoming menu snapshots. A draft
    // can be submitted when editing ends, and Play flushes any still pending.
    class StartupEdits {
    public:
        void inputText(const char* label, const char* current, size_t capacity, const char* displayLabel = nullptr);
        void inputInt(const char* label, int current, int step, int stepFast,
                      std::optional<StartupIntRange> range = std::nullopt, const char* displayLabel = nullptr);
        void checkbox(const char* label, bool current, const char* displayLabel = nullptr);
        std::string text(const char* label, const char* current) const;
        std::optional<int> integer(const char* label, int current) const;
        bool checked(const char* label, bool current) const;
        bool has(const char* label) const { return drafts.find(label) != drafts.end(); }
        bool empty() const { return drafts.empty(); }
        bool ready(const char* label) const;
        void markSubmitted(const std::string& label);
        void markSubmitted();
        void markRejected(const std::string& id, const DrawListElem& value, const std::string& reason = {});
        void discard(const char* label) { drafts.erase(label); }
        std::string collect(const DrawList& menu, std::vector<StartupChange>& changes, bool readyOnly = false,
                            const std::vector<std::string>* prerequisites = nullptr);
        void clear() { drafts.clear(); editStarts.clear(); }

    private:
        struct Draft {
            std::string value;
            bool ready = false;
            std::string rejection;
        };
        void record(const char* label, const std::string& value, const std::string& current, bool ready = false);
        void observeTextEdit(const char* label, const std::string& before, const char* after,
                             const std::string& current, bool changed);
        void drawRejection(const char* label, const char* displayLabel) const;
        std::map<std::string, Draft, std::less<>> drafts;
        std::map<std::string, std::string, std::less<>> editStarts;
    };

    class DrawList {
    public:
        void pushStep(DrawStep step, bool forceSync);
        void pushStep(DrawStep step, bool forceSync, bool applyOnPlay);
        void pushBool(bool b);
        void pushInt(int i);
        void pushFloat(float f);
        void pushDouble(double d);
        void pushString(std::string str);

        // diffIsEvent is set for a button or radio button press, a change
        // with no value of its own that must not be merged with another.
        void draw(std::string& diffId, DrawListElem& diffValue, bool& syncRequired, bool waitingForSync = false,
                  bool* diffIsEvent = nullptr);
        // The client may lock a combo before receiving the server's next menu.
        void draw(std::string& diffId, DrawListElem& diffValue, bool& syncRequired, bool waitingForSync,
                  bool* diffIsEvent, const char* disabledCombo);
        void draw(std::string& diffId, DrawListElem& diffValue, bool& syncRequired, bool waitingForSync,
                  bool* diffIsEvent, const char* disabledCombo, StartupEdits& edits, bool startupLocked);
        const DrawListElem* startupValue(const std::string& id) const;
        bool isTypedStartupControl(const std::string& id) const;
        const std::vector<std::string>* startupActionPrerequisites(const std::string& id) const;
        
        static int loadItem(DrawListElem& elem, const uint8_t* data, int len);
        int load(const void* data, int len);
        static int storeItem(DrawListElem& elem, void* data, int len);
        int store(void* data, int len);
        static int getItemSize(DrawListElem& elem);
        int getSize();
        bool checkTypes(int firstId, int n, ...);
        bool validate();

        std::vector<DrawListElem> elements;

    private:
        friend class StartupEdits;
        struct StartupEntry {
            size_t offset;
            std::vector<std::string> prerequisites;
        };
        std::vector<StartupEntry> startupOrder;
        std::map<std::string, std::vector<std::string>> startupActions;
        void drawImpl(std::string& diffId, DrawListElem& diffValue, bool& syncRequired, bool waitingForSync,
                      bool* diffIsEvent, const char* disabledCombo, StartupEdits* edits, bool startupLocked);
    };

    // Rec/Play functions
    // TODO: Maybe move verification to the load function instead of checking in drawFrame
    void init(bool server);
    void setDiff(std::string id, SmGui::DrawListElem value);
    // Server mode: whether the last diff was dropped because it named a
    // widget drawn disabled. Clears the flag.
    bool takeDiffRejected();
    void startRecord(DrawList* dl, bool boundedStartupInts = false);
    void stopRecord();
    void RecordStartupControl(const source_controls::StartupControl& control);
    void RecordStartupAction(const char* id, const char* label, const std::vector<std::string>& prerequisites);

    // Signaling Functions
    void ForceSync();
    
    // Format functions
    void FillWidth();
    void SameLine();
    void BeginDisabled();
    void EndDisabled();
    void Separator();

    // Widget functions
    bool Combo(const char *label, int *current_item, const char *items_separated_by_zeros, int popup_max_height_in_items = -1);
    bool Button(const char *label, ImVec2 size = ImVec2(0, 0));
    void Columns(int count = 1, const char *id = (const char *)0, bool border = true);
    void NextColumn();
    bool RadioButton(const char *label, bool active);
    void BeginGroup();
    void EndGroup();
    void LeftLabel(const char *text);
    bool SliderInt(const char *label, int *v, int v_min, int v_max, FormatString format = FMT_STR_INT_DEFAULT, ImGuiSliderFlags flags = 0);
    bool SliderFloatWithSteps(const char *label, float *v, float v_min, float v_max, float v_step, FormatString display_format = FMT_STR_FLOAT_THREE_DECIMAL);
    bool InputInt(const char *label, int *v, int step = 1, int step_fast = 100, ImGuiInputTextFlags flags = 0);
    bool InputFloat(const char *label, float *v, float step = 0.0f, float step_fast = 0.0f, const char *format = "%.3f", ImGuiInputTextFlags flags = 0);
    bool InputDouble(const char *label, double *v, double step = 0.0, double step_fast = 0.0, const char *format = "%.6f", ImGuiInputTextFlags flags = 0);
    bool Checkbox(const char *label, bool *v);
    bool SliderFloat(const char *label, float *v, float v_min, float v_max, FormatString format = FMT_STR_FLOAT_THREE_DECIMAL, ImGuiSliderFlags flags = 0);
    bool InputText(const char *label, char *buf, size_t buf_size, ImGuiInputTextFlags flags = 0);
    bool InputTextOnPlay(const char* label, char* value, size_t capacity, StartupEdits& edits);
    bool InputIntOnPlay(const char* label, int* value, int step, int stepFast, StartupEdits& edits,
                        std::optional<StartupIntRange> range = std::nullopt);
    // On blur, startup checkboxes wait for preceding fields, e.g. Raw IQ for an endpoint.
    bool CheckboxOnPlay(const char* label, bool* value, StartupEdits& edits);
    // Plain forms: the string is displayed verbatim. Dynamic / untrusted
    // strings (device labels, network-sourced names, error text) go here,
    // so a '%' in them is never interpreted.
    void Text(const char* str);
    void TextColored(const ImVec4 &col, const char *str);

    // printf-style formatting forms. Distinct names: an overload taking
    // (const char*, ...) would be ambiguous with the verbatim form above
    // for single-string calls.
    void TextF(const char* fmt, ...) SMGUI_PRINTF(1, 2);
    void TextColoredF(const ImVec4 &col, const char *fmt, ...) SMGUI_PRINTF(2, 3);
    void LeftLabelF(const char* fmt, ...) SMGUI_PRINTF(1, 2);
    void OpenPopup(const char *str_id, ImGuiPopupFlags popup_flags = 0);
    bool BeginPopup(const char *str_id, ImGuiWindowFlags flags = 0);
    void EndPopup();

    bool BeginTable(const char *str_id, int column, ImGuiTableFlags flags = 0, const ImVec2 &outer_size = ImVec2((0.0F), (0.0F)), float inner_width = (0.0F));
    void EndTable();
    void TableNextRow(ImGuiTableRowFlags row_flags = 0, float min_row_height = (0.0F));
    void TableSetColumnIndex(int column_n);
    void SetNextItemWidth(float item_width);

    // Config configs
    void ForceSyncForNext();

}
