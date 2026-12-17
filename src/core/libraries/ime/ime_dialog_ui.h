// SPDX-FileCopyrightText: Copyright 2024 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <vector>
#include <imgui.h>
#include "common/cstring.h"
#include "common/types.h"
#include "core/libraries/ime/ime_composition.h"
#include "core/libraries/ime/ime_dialog.h"
#include "core/libraries/ime/ime_kb_layout.h"
#include "core/libraries/ime/ime_ui_shared.h"
#include "imgui/imgui_layer.h"

namespace Libraries::ImeDialog {

class ImeDialogUi;
} // namespace Libraries::ImeDialog

namespace Libraries::Ime {
struct ImePanelMetrics;
}

namespace Libraries::ImeDialog {

class ImeDialogState final {
    friend ImeDialogUi;

    bool input_changed = false;
    OrbisImeOption option = OrbisImeOption::DEFAULT;
    int caret_index = 0;
    int caret_byte_index = 0;
    bool caret_dirty = false;
    bool use_over2k = false;
    OrbisImePositionAndForm panel_layout{};
    bool panel_layout_valid = false;
    OrbisImePositionAndForm displayed_layout{};
    bool displayed_layout_valid = false;
    u32 panel_req_width = 0;
    u32 panel_req_height = 0;
    u32 panel_full_height = 0;
    OrbisImeExtOption ext_option = OrbisImeExtOption::DEFAULT;
    OrbisImeDisableDevice disable_device = OrbisImeDisableDevice::DEFAULT;
    OrbisImePanelPriority panel_priority = OrbisImePanelPriority::Default;
    Libraries::Ime::ImeStyleConfig style_config{};

    s32 user_id{};
    bool is_multi_line{};
    bool is_numeric{};
    bool fixed_position{};
    OrbisImeType type{};
    OrbisImeLanguage supported_languages{};
    OrbisImeLanguage input_languages{};
    Libraries::Ime::ImeComposition composition;
    std::shared_ptr<const Libraries::Ime::ImeDictionary> application_dictionary;
    OrbisImeEnterLabel enter_label{};
    OrbisImeTextFilter text_filter{};
    u32 max_text_length{};
    char16_t* text_buffer{};
    std::vector<char16_t> original_text;
    std::vector<char> title;
    std::vector<char> placeholder;

    // A character can hold up to 4 bytes in UTF-8
    Common::CString<(ORBIS_IME_DIALOG_MAX_TEXT_LENGTH + ORBIS_IME_MAX_EXPANDED_PREEDIT_LENGTH) * 4 +
                    1>
        current_text;

public:
    struct TextFilterInput {
        OrbisImeTextFilter filter;
        std::u16string text;
        u32 max_length;
        u32 caret;
    };

    ImeDialogState();
    ImeDialogState(const OrbisImeDialogParam* param, const OrbisImeParamExtended* extended,
                   std::u16string_view dialog_title, std::u16string_view dialog_placeholder);
    ImeDialogState(const ImeDialogState& other) = delete;
    ImeDialogState& operator=(ImeDialogState&& other);

    bool CopyTextToOrbisBuffer(bool use_original);
    std::optional<TextFilterInput> TakeTextFilterInput();
    void ApplyFilteredText(const TextFilterInput& input, u32 original_caret);
    bool NormalizeNewlines();
    bool ClampCurrentTextToMaxLen();
};

class ImeDialogUi final : public ImGui::Layer {
    enum class EditMenuPopup : u8 {
        None = 0,
        Main = 1,
        Actions = 2,
    };

    ImeDialogState* state{};
    OrbisImeDialogStatus* status{};
    OrbisImeDialogResult* result{};

    bool keypanel_hidden = false;
    bool first_render = true;
    bool keyboard_grid_rendered = false;
    bool accept_armed = false;
    bool native_input_active = false;
    bool direct_input_enabled = false;
    bool native_accept_pressed = false;
    bool native_newline_pressed = false;
    std::vector<Libraries::Ime::ImeKeyboardText> composition_input;
    std::optional<Libraries::Ime::ImeKeyboardContext> input_context;
    int preferred_caret_column = -1;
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
    Libraries::Ime::ImeEdgeWrapNavState panel_vertical_nav_state{};
    bool panel_position_initialized = false;
    bool panel_layout_anchor_initialized = false;
    bool panel_drag_active = false;
    bool gamepad_input_capture_active = false;
    ImVec2 panel_position{};
    Libraries::Ime::ImeViewportMetrics panel_viewport{};
    ImVec2 panel_layout_anchor{};
    ImVec2 panel_drag_press_offset{};
    int input_cursor_utf16 = 0;
    int input_cursor_byte = 0;
    int input_selection_start_byte = 0;
    int input_selection_end_byte = 0;
    int text_select_anchor_utf16 = -1;
    int text_select_focus_utf16 = -1;
    int top_virtual_col = 0;
    Libraries::Ime::PanelSelectionTarget panel_selection =
        Libraries::Ime::PanelSelectionTarget::Keyboard;
    int pending_keyboard_row = -1;
    int pending_keyboard_col = -1;
    int last_keyboard_selected_row = 0;
    int last_keyboard_selected_col = 0;
    int edit_menu_index = 0;
    Libraries::Ime::ImeKbLayoutSelection kb_layout_selection{};
    Libraries::Ime::ImeKeyboardLanguagePicker language_picker;
    Libraries::Ime::ImeKbLayoutSelection last_nav_layout_selection{};
    bool nav_layout_selection_initialized = false;
    Libraries::Ime::ImeKbLayoutFamily kb_alpha_family = Libraries::Ime::ImeKbLayoutFamily::Alphabet;
    std::recursive_mutex draw_mutex;

public:
    explicit ImeDialogUi(ImeDialogState* state = nullptr, OrbisImeDialogStatus* status = nullptr,
                         OrbisImeDialogResult* result = nullptr);
    ~ImeDialogUi() override;
    ImeDialogUi(const ImeDialogUi& other) = delete;
    ImeDialogUi& operator=(ImeDialogUi&& other);

    void Draw() override;
    bool GetPanelPosition(OrbisImePositionAndForm* position);

private:
    void FinishDialog(OrbisImeDialogEndStatus endstatus, bool restore_original, const char* reason);
    void Free();
    void UpdateComposition();
    void ConfirmComposition(int index = -1);
    void CancelComposition();

    bool DrawInputText(const Libraries::Ime::ImePanelMetrics& metrics,
                       bool pointer_selection_enabled);
    static int InputTextCallback(ImGuiInputTextCallbackData* data);
};

} // namespace Libraries::ImeDialog
