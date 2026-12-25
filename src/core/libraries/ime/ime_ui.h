// SPDX-FileCopyrightText: Copyright 2024 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <mutex>
#include <optional>
#include <string>
#include <imgui.h>
#include <queue>
#include "imgui/imgui_layer.h"

#include "common/cstring.h"
#include "common/scope_exit.h"
#include "common/types.h"

#include "core/libraries/ime/ime_composition.h"
#include "core/libraries/ime/ime_kb_layout.h"
#include "core/libraries/ime/ime_ui_shared.h"
#include "ime.h"

namespace Libraries::Ime {

class ImeHandler;
class ImeUi;
struct ImePanelMetrics;

class ImeState {
    friend class ImeHandler;
    friend class ImeUi;

    char16_t* text_buffer{};
    u32 max_text_length = 0;
    u32 max_preedit_length = 0;
    OrbisImeLanguage input_languages{};
    ImeComposition composition;

    // A character can hold up to 4 bytes in UTF-8
    Common::CString<(ORBIS_IME_MAX_TEXT_LENGTH + ORBIS_IME_MAX_EXPANDED_PREEDIT_LENGTH) * 4 + 1>
        current_text;
    std::u16string reported_text;
    std::optional<OrbisImeTextAreaProperty> reported_preedit;
    u32 reported_caret_index = 0;
    u64 text_revision = 0;
    u64 caret_revision = 0;
    u64 candidate_revision = 0;
    s32 candidate_count = 0;
    bool reported_candidate_list = false;
    OrbisImePositionAndForm panel_layout{};
    OrbisImeCaret caret_geometry{};
    std::array<OrbisImeTextGeometry, 4> text_geometry{};
    u32 selection_index = 0;
    u32 selection_length = 0;
    int caret_index = 0;
    int caret_byte_index = 0;
    bool caret_dirty = false;
    bool geometry_dirty = false;

    struct QueuedEvent {
        OrbisImeEvent event;
        std::u16string text;
        bool text_edit;
        u64 revision;
        int selection_anchor = -1;
        u64 caret_revision = 0;
        bool preedit = false;
        u64 candidate_revision = 0;
        bool resync = false;
        ImeKeyboardLink keyboard_link;
    };
    struct OverflowFinish {
        OrbisImeEventId id;
        std::optional<QueuedEvent> text;
        ImeKeyboardLink keyboard_link;
        OrbisImeDeviceType device = OrbisImeDeviceType::None;
    };
    static constexpr std::size_t MaxQueuedEvents = 256;
    std::queue<QueuedEvent> event_queue;
    std::mutex queue_mutex;
    bool event_overflow = false;
    bool lost_text_event = false;
    std::optional<OverflowFinish> overflow_finish_event;
    ImeKeyboardLink keyboard_link;
    OrbisImeDeviceType input_device = OrbisImeDeviceType::None;
    OrbisImeDeviceType reported_device = OrbisImeDeviceType::None;
    OrbisImeDeviceType event_source_device = OrbisImeDeviceType::None;
    u64 opening_deactivations = 0;
    bool aborted = false;
    bool abort_pending = false;
    bool updating = false;

    void QueueDeviceChange(OrbisImeDeviceType device);
    QueuedEvent CaptureDeviceChange(OrbisImeDeviceType device) const;

public:
    ImeState() = default;
    explicit ImeState(const OrbisImeParam* param);

    void SendEvent(OrbisImeEvent* event, bool text_edit = false, int selection_anchor = -1,
                   std::u16string text = {}, char16_t input_character = 0);
    void SendTextEvent(u32 caret, u32 edit_index, s32 edit_length, std::u16string text,
                       char16_t input_character = 0);
    void SendFinishEvent(OrbisImeEventId id);
    void UseInputDevice(OrbisImeDeviceType device);
    auto BindKeyboardLink(ImeKeyboardLink link,
                          OrbisImeDeviceType device = OrbisImeDeviceType::ExtKeyboard) {
        return detail::MakeScopeGuard(
            [this, previous = std::exchange(keyboard_link, std::move(link)),
             previous_device = std::exchange(event_source_device, device)]() mutable {
                keyboard_link = std::move(previous);
                event_source_device = previous_device;
            });
    }
    QueuedEvent CaptureEvent(const OrbisImeEvent& event, bool text_edit, int selection_anchor,
                             std::u16string text) const;
    QueuedEvent CaptureResync() const;
    std::u16string CurrentText() const;

    void SetText(const char16_t* text, u32 length);
    void SetCaret(u32 position);
};

class ImeUi : public ImGui::Layer {
    friend class ImeHandler;
    enum class EditMenuPopup : u8 {
        None = 0,
        Main = 1,
        Actions = 2,
    };

    ImeState* state{};
    OrbisImeParam ime_param_storage{};
    OrbisImeParamExtended extended_param_storage{};
    const OrbisImeParam* ime_param{};
    const OrbisImeParamExtended* extended_param{};
    ImeStyleConfig style_config{};
    std::shared_ptr<const ImeDictionary> application_dictionary;

    u32 input_method_state = ~0U;
    bool keypanel_hidden = false;
    bool first_render = true;
    u64 observed_deactivations = 0;
    bool keyboard_grid_rendered = false;
    u32 requested_panel_width = 0;
    u32 requested_panel_height = 0;
    bool accept_armed = false;
    bool native_input_active = false;
    bool direct_input_enabled = false;
    bool dispatching_caret_move = false;
    bool native_accept_pressed = false;
    bool native_newline_pressed = false;
    std::vector<Libraries::Ime::ImeKeyboardText> composition_input;
    std::vector<ImeKeyboardKey> keyboard_keys;
    std::optional<Libraries::Ime::ImeKeyboardContext> input_context;
    std::vector<std::string> published_candidates;
    bool candidate_events_active = false;
    std::u16string last_input_text;
    int last_input_caret = -1;
    bool pointer_navigation_active = true;
    Libraries::Ime::ImeGyroPointer gyro_pointer;
    EditMenuPopup edit_menu_popup = EditMenuPopup::None;
    bool menu_activate_armed = true;
    bool l2_shortcut_armed = true;
    bool request_input_focus = false;
    bool request_input_select_all = false;
    bool text_select_mode = false;
    bool pending_input_selection_apply = false;
    double virtual_triangle_next_repeat_time = 0.0;
    Libraries::Ime::OskPadInputState panel_pad_state;
    bool prev_virtual_square_down = false;
    bool prev_virtual_l1_down = false;
    bool prev_virtual_r1_down = false;
    double virtual_square_next_repeat_time = 0.0;
    double virtual_l1_next_repeat_time = 0.0;
    double virtual_r1_next_repeat_time = 0.0;
    ImeEdgeWrapNavState panel_vertical_nav_state{};
    bool panel_position_initialized = false;
    bool panel_drag_active = false;
    bool gamepad_input_capture_active = false;
    ImVec2 panel_position{};
    Libraries::Ime::ImeViewportMetrics panel_viewport{};
    int input_cursor_utf16 = 0;
    int input_cursor_byte = 0;
    int input_selection_start_byte = 0;
    int input_selection_end_byte = 0;
    int text_select_anchor_utf16 = -1;
    int text_select_focus_utf16 = -1;
    int top_virtual_col = 0;
    PanelSelectionTarget panel_selection = PanelSelectionTarget::Keyboard;
    int pending_keyboard_row = -1;
    int pending_keyboard_col = -1;
    int last_keyboard_selected_row = 0;
    int last_keyboard_selected_col = 0;
    int edit_menu_index = 0;
    ImeKbLayoutSelection kb_layout_selection{};
    ImeKeyboardLanguagePicker language_picker;
    ImeKbLayoutSelection last_nav_layout_selection{};
    bool nav_layout_selection_initialized = false;
    ImeKbLayoutFamily kb_alpha_family = ImeKbLayoutFamily::Alphabet;
    std::recursive_mutex draw_mutex;

public:
    explicit ImeUi(ImeState* state = nullptr, const OrbisImeParam* param = nullptr,
                   const OrbisImeParamExtended* extended = nullptr);
    ~ImeUi() override;
    ImeUi(const ImeUi& other) = delete;

    void Draw() override;
    void Close();
    void DisableController();
    bool SelectCandidate(s32 index, bool confirm);

private:
    void RequestCaretMove(OrbisImeCaretMovementDirection direction, bool selecting);
    void SetCaret(u32 position);
    void UpdateComposition();
    void ConfirmComposition(int index = -1);
    void CancelComposition();

    ImeKeyboardLink FindKeyboardLink(ImGuiKey key) const;
    bool DrawInputText(const ImePanelMetrics& metrics, bool pointer_selection_enabled);

    static int InputTextCallback(ImGuiInputTextCallbackData* data);
};

}; // namespace Libraries::Ime
