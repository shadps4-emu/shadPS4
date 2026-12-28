// SPDX-FileCopyrightText: Copyright 2024 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <string>
#include <utility>
#include <vector>
#include <imgui_internal.h>
#include "core/emulator_settings.h"
#include "core/libraries/ime/ime_kb_layout.h"
#include "core/libraries/ime/ime_keyboard.h"
#include "core/libraries/ime/ime_ui_shared.h"
#include "core/libraries/pad/pad.h"
#include "core/libraries/system/systemservice.h"
#include "ime_ui.h"
#include "imgui/imgui_std.h"
#include "imgui/renderer/imgui_core.h"

namespace Libraries::Ime {

using namespace ImGui;

ImeState::ImeState(const OrbisImeParam* param) {
    if (!param) {
        LOG_ERROR(Lib_Ime, "Invalid IME parameters");
        return;
    }
    if (!param->work) {
        LOG_ERROR(Lib_Ime, "Invalid work buffer pointer");
        return;
    }
    if (!param->inputTextBuffer) {
        LOG_ERROR(Lib_Ime, "Invalid text buffer pointer");
        return;
    }
    panel_layout = {OrbisImePanelType::Osk, param->posx, param->posy, param->horizontal_alignment,
                    param->vertical_alignment};
    GetImePanelSize(*param, panel_layout.width, panel_layout.height);
    input_languages =
        GetImeInputLanguages(param->supported_languages, param->option, param->user_id);
    text_buffer = param->inputTextBuffer;
    max_text_length = std::min(param->maxTextLength, ORBIS_IME_MAX_TEXT_LENGTH);
    max_preedit_length = True(param->option & OrbisImeOption::EXPANDED_PREEDIT_BUFFER)
                             ? ORBIS_IME_MAX_EXPANDED_PREEDIT_LENGTH
                             : ORBIS_IME_MAX_PREEDIT_LENGTH;

    if (text_buffer) {
        std::size_t text_len = 0;
        while (text_len < max_text_length && text_buffer[text_len]) {
            ++text_len;
        }
        reported_text.assign(text_buffer, text_len);
        Libraries::Ime::ConvertOrbisToUTF8(text_buffer, text_len, current_text.begin(),
                                           ORBIS_IME_MAX_TEXT_LENGTH * 4 + 1);
    }
    const int current_len_utf16 = Utf16CountFromUtf8Range(
        current_text.begin(), current_text.begin() + static_cast<int>(current_text.size()));
    caret_index = current_len_utf16;
    reported_caret_index = current_len_utf16;
    caret_byte_index = Utf8ByteIndexFromUtf16Index(current_text.begin(), caret_index);
    caret_dirty = true;
}

void ImeState::UseInputDevice(OrbisImeDeviceType device) {
    std::scoped_lock lock(queue_mutex);
    QueueDeviceChange(device);
}

void ImeState::QueueDeviceChange(OrbisImeDeviceType device) {
    if (device == OrbisImeDeviceType::None || input_device == device) {
        return;
    }
    input_device = device;
    if (event_overflow || event_queue.size() >= MaxQueuedEvents) {
        event_overflow = true;
        return;
    }
    event_queue.push(CaptureDeviceChange(device));
}

ImeState::QueuedEvent ImeState::CaptureDeviceChange(OrbisImeDeviceType device) const {
    OrbisImeEvent event{};
    event.id = OrbisImeEventId::ChangeDevice;
    event.param.device_type = device;
    return CaptureEvent(event, false, -1, {});
}

void ImeState::SendEvent(OrbisImeEvent* event, bool text_edit, int selection_anchor,
                         std::u16string text, char16_t input_character) {
    std::scoped_lock lock(queue_mutex);
    QueueDeviceChange(event_source_device);
    auto pair = RecordImeKeyboardEvent(keyboard_link, input_character);
    if (event_overflow || event_queue.size() >= MaxQueuedEvents) {
        event_overflow = true;
        lost_text_event |= event->id == OrbisImeEventId::UpdateText;
        if (!overflow_finish_event && (event->id == OrbisImeEventId::PressEnter ||
                                       event->id == OrbisImeEventId::PressClose)) {
            overflow_finish_event =
                OverflowFinish{event->id, std::nullopt, std::move(pair), input_device};
            if (std::exchange(lost_text_event, false)) {
                overflow_finish_event->text = CaptureResync();
            }
        }
        return;
    }
    auto queued = CaptureEvent(*event, text_edit, selection_anchor, std::move(text));
    queued.keyboard_link = std::move(pair);
    event_queue.push(std::move(queued));
}

ImeState::QueuedEvent ImeState::CaptureEvent(const OrbisImeEvent& event, bool text_edit,
                                             int selection_anchor, std::u16string text) const {
    QueuedEvent queued{event,         std::move(text),  text_edit,
                       text_revision, selection_anchor, caret_revision};
    queued.candidate_revision = candidate_revision;
    if (event.id == OrbisImeEventId::CandidateWord) {
        queued.text.assign(event.param.candidate_word);
    }
    if (event.id == OrbisImeEventId::UpdateText && selection_length != 0) {
        queued.event.param.text.area_num = 2;
        queued.event.param.text.text_area[1] = {OrbisImeTextAreaMode::Select, selection_index,
                                                static_cast<s32>(selection_length)};
    }
    if (event.id == OrbisImeEventId::UpdateText && composition.Active()) {
        queued.preedit = true;
        const u32 area = queued.event.param.text.area_num;
        if (area < 4) {
            queued.event.param.text.text_area[area] = {OrbisImeTextAreaMode::Preedit,
                                                       static_cast<u32>(composition.Start()),
                                                       composition.Length()};
            ++queued.event.param.text.area_num;
        }
    }
    return queued;
}

ImeState::QueuedEvent ImeState::CaptureResync() const {
    OrbisImeEvent event{};
    event.id = OrbisImeEventId::UpdateText;
    event.param.text.caret_index = caret_index;
    event.param.text.area_num = 1;
    event.param.text.text_area[0].mode = OrbisImeTextAreaMode::Edit;
    auto queued = CaptureEvent(event, true, -1, CurrentText());
    queued.resync = true;
    return queued;
}

void ImeState::SendTextEvent(u32 caret, u32 edit_index, s32 edit_length, std::u16string text,
                             char16_t input_character) {
    OrbisImeEvent event{};
    event.id = OrbisImeEventId::UpdateText;
    event.param.text.caret_index = caret;
    event.param.text.area_num = 1;
    event.param.text.text_area[0] = {OrbisImeTextAreaMode::Edit, edit_index, edit_length};
    SendEvent(&event, true, -1, std::move(text), input_character);
}

void ImeState::SendFinishEvent(OrbisImeEventId id) {
    OrbisImeEvent event{};
    event.id = id;
    SendEvent(&event);
}

void ImeState::SetText(const char16_t* text, u32 length) {
    if (!text) {
        LOG_WARNING(Lib_Ime, "ImeState::SetText received null text pointer");
        return;
    }

    composition.Clear();
    candidate_count = 0;
    reported_candidate_list = false;
    ++candidate_revision;
    ++text_revision;
    selection_index = selection_length = 0;
    const u32 clamped_len = std::min(length, max_text_length);
    Libraries::Ime::ConvertOrbisToUTF8(text, clamped_len, current_text.begin(),
                                       current_text.capacity());

    const int len_utf16 = Utf16CountFromUtf8Range(
        current_text.begin(), current_text.begin() + static_cast<int>(current_text.size()));
    caret_index = len_utf16;
    reported_text.assign(text, static_cast<size_t>(len_utf16));
    reported_preedit.reset();
    reported_caret_index = len_utf16;
    caret_byte_index = static_cast<int>(current_text.size());
    caret_dirty = true;
}

std::u16string ImeState::CurrentText() const {
    std::array<char16_t, ORBIS_IME_MAX_TEXT_LENGTH + ORBIS_IME_MAX_EXPANDED_PREEDIT_LENGTH + 1>
        text;
    const auto capacity =
        std::min<std::size_t>(current_text.size() + 1, max_text_length + max_preedit_length + 1);
    Libraries::Ime::ConvertUTF8ToOrbis(current_text.begin(), current_text.size(), text.data(),
                                       capacity);
    return std::u16string(text.data());
}

void ImeState::SetCaret(u32 position) {
    if (reported_caret_index != position) {
        ++caret_revision;
    }
    reported_caret_index = position;
    const int len_utf16 = Utf16CountFromUtf8Range(
        current_text.begin(), current_text.begin() + static_cast<int>(current_text.size()));
    const int next_caret = std::clamp(static_cast<int>(position), 0, len_utf16);
    caret_dirty |= caret_index != next_caret;
    caret_index = next_caret;
    caret_byte_index = Utf8ByteIndexFromUtf16Index(current_text.begin(), next_caret);
    LOG_DEBUG(Lib_Ime, "ImeState::SetCaret requested={}, applied={} (len={})", position,
              caret_index, len_utf16);
}

ImeUi::ImeUi(ImeState* state, const OrbisImeParam* param, const OrbisImeParamExtended* extended)
    : state(state), ime_param_storage(param ? *param : OrbisImeParam{}),
      extended_param_storage(extended ? *extended : OrbisImeParamExtended{}),
      ime_param(param ? &ime_param_storage : nullptr),
      extended_param(extended ? &extended_param_storage : nullptr),
      style_config(ResolveImeStyleConfig(extended)) {
    if (param) {
        requested_panel_width = state->panel_layout.width;
        requested_panel_height = state->panel_layout.height;
        application_dictionary = LoadImeApplicationDictionary(extended);
        const OrbisImeExtOption ext_option =
            extended_param ? extended_param->option : OrbisImeExtOption::DEFAULT;
        const OrbisImePanelPriority panel_priority =
            extended_param ? extended_param->priority : OrbisImePanelPriority::Default;
        kb_layout_selection = ResolveInitialKbLayoutSelection(ext_option, panel_priority,
                                                              state->input_languages, param->type);
        InitializeImeKeyboardLanguages(language_picker, kb_layout_selection, state->input_languages,
                                       param->option, param->user_id);
        kb_layout_selection.multiline = True(param->option & OrbisImeOption::MULTILINE);
        InitializeImeKeyboardCase(kb_layout_selection, state->current_text.size() == 0,
                                  param->option);
        if (param->type == OrbisImeType::Default &&
            False(param->option & OrbisImeOption::PASSWORD)) {
            state->composition.Configure(
                kb_layout_selection.variant, EmulatorSettings.GetImeDictionaryDir(),
                True(ime_param->option & OrbisImeOption::EXPANDED_PREEDIT_BUFFER),
                application_dictionary,
                extended_param && True(extended_param->option &
                                       OrbisImeExtOption::ADDITIONAL_DICTIONARY_PRIORITY_MODE));
        }
        kb_layout_selection.options = static_cast<u32>(param->option);
        last_nav_layout_selection = kb_layout_selection;
        nav_layout_selection_initialized = true;
        kb_alpha_family = (kb_layout_selection.family == ImeKbLayoutFamily::Alternate)
                              ? ImeKbLayoutFamily::Alternate
                              : ImeKbLayoutFamily::Alphabet;
        InitializeDefaultOskSelectionAnchor(kb_layout_selection, ext_option, pending_keyboard_row,
                                            pending_keyboard_col, last_keyboard_selected_row,
                                            last_keyboard_selected_col);
        direct_input_enabled = IsImeDirectInputEnabled(
            param->supported_languages, param->type,
            extended_param ? extended_param->disable_device : OrbisImeDisableDevice::DEFAULT,
            language_picker.requires_direct_input);
        native_input_active = direct_input_enabled;
        request_input_focus = native_input_active;
        NotifyImeKeyboardLayoutFallback(state->input_languages, param->type);
        if (!extended_param ||
            False(extended_param->disable_device & OrbisImeDisableDevice::CONTROLLER)) {
            ImGui::Core::AcquireGamepadInputCapture();
            gamepad_input_capture_active = true;
        }
    }
}

ImeUi::~ImeUi() {
    Close();
}

void ImeUi::DisableController() {
    std::scoped_lock lock(draw_mutex);
    extended_param_storage.disable_device |= OrbisImeDisableDevice::CONTROLLER;
    extended_param = &extended_param_storage;
    if (gamepad_input_capture_active) {
        ImGui::Core::ReleaseGamepadInputCapture();
        gamepad_input_capture_active = false;
    }
}

void ImeUi::RequestCaretMove(OrbisImeCaretMovementDirection direction, bool selecting) {
    if (selecting && !text_select_mode) {
        const int start = state->selection_length ? state->selection_index : state->caret_index;
        const int end = start + state->selection_length;
        text_select_anchor_utf16 = state->caret_index == start ? end : start;
    }
    text_select_mode = selecting;
    OrbisImeEvent event{};
    event.id = OrbisImeEventId::UpdateCaret;
    event.param.caret_move = direction;
    state->SendEvent(&event, false, selecting ? text_select_anchor_utf16 : -1);
}

void ImeUi::SetCaret(u32 position) {
    if (state->composition.Active() &&
        (position < static_cast<u32>(state->composition.Start()) ||
         position > static_cast<u32>(state->composition.Start() + state->composition.Length()))) {
        ConfirmComposition();
    }
    state->SetCaret(position);
    text_select_focus_utf16 = state->caret_index;
    if (!text_select_mode) {
        text_select_anchor_utf16 = state->caret_index;
    }
    const int anchor =
        std::clamp(text_select_anchor_utf16, 0, static_cast<int>(state->reported_text.size()));
    state->selection_index = std::min(anchor, state->caret_index);
    state->selection_length = std::abs(anchor - state->caret_index);
    input_cursor_utf16 = state->caret_index;
    input_cursor_byte = state->caret_byte_index;
    input_selection_start_byte =
        Utf8ByteIndexFromUtf16Index(state->current_text.begin(), state->selection_index);
    input_selection_end_byte = Utf8ByteIndexFromUtf16Index(
        state->current_text.begin(), state->selection_index + state->selection_length);
    state->caret_dirty = true;
}

void ImeUi::UpdateComposition() {
    auto& composition = state->composition;
    const auto preview = composition.Preview();
    state->current_text.FromString(preview);
    state->caret_index = composition.Caret();
    state->caret_byte_index = Utf8ByteIndexFromUtf16Index(preview.c_str(), state->caret_index);
    state->caret_dirty = true;
    state->selection_index = state->selection_length = 0;
    input_cursor_utf16 = state->caret_index;
    input_cursor_byte = input_selection_start_byte = input_selection_end_byte =
        state->caret_byte_index;
    text_select_mode = false;
    state->SendTextEvent(state->caret_index, 0, 0, state->CurrentText());
    if (!extended_param ||
        False(extended_param->option & OrbisImeExtOption::DISABLE_LIST_FOR_EXT_KEYBOARD) ||
        (!native_input_active && !candidate_events_active)) {
        return;
    }
    if (!candidate_events_active || published_candidates != composition.Candidates()) {
        candidate_events_active = true;
        ++state->candidate_revision;
        state->candidate_count = -1;
        published_candidates = composition.Candidates();
        OrbisImeEvent list{};
        list.id = OrbisImeEventId::CandidateListStart;
        state->SendEvent(&list, false);
        for (const auto& candidate : published_candidates) {
            std::array<char16_t, ORBIS_IME_MAX_CANDIDATE_WORD_LENGTH + 1> word{};
            Libraries::Ime::ConvertUTF8ToOrbis(candidate.data(), candidate.size(), word.data(),
                                               word.size());
            list.id = OrbisImeEventId::CandidateWord;
            list.param.candidate_word = word.data();
            state->SendEvent(&list, false);
        }
        list.id = OrbisImeEventId::CandidateListEnd;
        list.param = {};
        state->SendEvent(&list, false);
    }
    if (composition.Selected() >= 0) {
        OrbisImeEvent selected{};
        selected.id = OrbisImeEventId::CandidateIndex;
        selected.param.candidate_index = composition.Selected();
        state->SendEvent(&selected, false);
    }
}

void ImeUi::ConfirmComposition(int index) {
    auto& composition = state->composition;
    if (!composition.Active()) {
        return;
    }
    if (index >= 0 && !composition.Select(index)) {
        return;
    }
    const int first = composition.Start();
    const int selected = composition.Selected();
    const auto previous = composition.CommittedText();
    const auto text = composition.Confirm();
    state->current_text.FromString(text);
    state->caret_index = composition.Caret();
    state->caret_byte_index = Utf8ByteIndexFromUtf16Index(text.c_str(), state->caret_index);
    state->caret_dirty = true;
    request_input_focus = native_input_active;
    input_cursor_utf16 = state->caret_index;
    input_cursor_byte = input_selection_start_byte = input_selection_end_byte =
        state->caret_byte_index;
    auto snapshot = state->CurrentText();
    const int inserted = state->caret_index - first;
    const int previous_length =
        Utf16CountFromUtf8Range(previous.data(), previous.data() + previous.size());
    const int removed = previous_length - (static_cast<int>(snapshot.size()) - inserted);
    if (removed > 0) {
        auto remaining = snapshot;
        remaining.erase(first, inserted);
        state->SendTextEvent(first, first, -removed, std::move(remaining));
    }
    state->SendTextEvent(state->caret_index, first, inserted, std::move(snapshot));
    published_candidates.clear();
    state->candidate_count = -1;
    if (std::exchange(candidate_events_active, false)) {
        OrbisImeEvent finished{};
        finished.id = OrbisImeEventId::CandidateDone;
        finished.param.candidate_index = selected;
        state->SendEvent(&finished, false);
    }
}

void ImeUi::CancelComposition() {
    auto& composition = state->composition;
    if (!composition.Active()) {
        return;
    }
    const int first = composition.Start();
    const auto text = composition.Cancel();
    state->current_text.FromString(text);
    state->caret_index = first;
    state->caret_byte_index = Utf8ByteIndexFromUtf16Index(text.c_str(), first);
    state->caret_dirty = true;
    request_input_focus = native_input_active;
    input_cursor_utf16 = first;
    input_cursor_byte = input_selection_start_byte = input_selection_end_byte =
        state->caret_byte_index;
    state->SendTextEvent(state->caret_index, 0, 0, state->CurrentText());
    published_candidates.clear();
    state->candidate_count = -1;
    if (std::exchange(candidate_events_active, false)) {
        OrbisImeEvent finished{};
        finished.id = OrbisImeEventId::CandidateCancel;
        state->SendEvent(&finished, false);
    }
}

bool ImeUi::SelectCandidate(s32 index, bool confirm) {
    std::scoped_lock lock(draw_mutex);
    if (!state || !state->composition.Select(index)) {
        return false;
    }
    if (confirm) {
        ConfirmComposition();
    } else {
        UpdateComposition();
    }
    return true;
}

void ImeUi::Draw() {
    std::unique_lock lock{draw_mutex};

    if (!state) {
        return;
    }
    const auto activity = SystemService::GetApplicationActivity();
    if (activity.deactivations != state->opening_deactivations &&
        True(ime_param->option & OrbisImeOption::DISABLE_RESUME)) {
        if (gamepad_input_capture_active) {
            DisableController();
        }
        return;
    }
    if (activity.background) {
        return;
    }
    const bool resumed = observed_deactivations != activity.deactivations;
    observed_deactivations = activity.deactivations;
    if (resumed) {
        accept_armed = false;
        if (native_input_active && !language_picker.IsVisible()) {
            request_input_focus = true;
            pending_input_selection_apply = true;
        }
    }

    const bool hide_keypanel = Libraries::Ime::IsImeKeyPanelHidden(
        ime_param->option, extended_param ? extended_param->option : OrbisImeExtOption::DEFAULT,
        extended_param ? extended_param->disable_device : OrbisImeDisableDevice::DEFAULT);
    if (hide_keypanel) {
        panel_selection = PanelSelectionTarget::Input;
        language_picker.index = -1;
        language_picker.openness = 0.0f;
        edit_menu_popup = EditMenuPopup::None;
    } else if (keypanel_hidden) {
        native_input_active = IsImeDirectInputEnabled(
            ime_param->supported_languages, ime_param->type,
            extended_param ? extended_param->disable_device : OrbisImeDisableDevice::DEFAULT,
            language_picker.requires_direct_input);
        request_input_focus = native_input_active;
        panel_selection = PanelSelectionTarget::Keyboard;
    }
    keypanel_hidden = hide_keypanel;
    const auto external_context = Libraries::Ime::GetImeExternalKeyboardContext();
    if (!input_context) {
        input_context = external_context;
    }
    if (hide_keypanel && !native_input_active) {
        native_input_active = true;
        request_input_focus = true;
    }
    const auto& ctx = *GetCurrentContext();
    const auto& io = ctx.IO;
    CaptureImeCompositionInput(state->composition, composition_input, native_input_active,
                               external_context, hide_keypanel && !direct_input_enabled,
                               &keyboard_keys);
    SCOPE_EXIT {
        keyboard_keys.clear();
    };
    const bool shortcut_modifier = io.ConfigMacOSXBehaviors ? io.KeySuper : io.KeyCtrl;
    const bool clipboard_allowed = False(ime_param->option & OrbisImeOption::DISABLE_COPY_PASTE);
    if (native_input_active && state->composition.Active() && shortcut_modifier) {
        constexpr std::array keys{ImGuiKey_A, ImGuiKey_C, ImGuiKey_X, ImGuiKey_V};
        const auto key = std::ranges::find_if(keys, [&](ImGuiKey key) {
            return (key == ImGuiKey_A || clipboard_allowed) && IsKeyPressed(key, false);
        });
        if (key != keys.end()) {
            auto input = state->BindKeyboardLink(FindKeyboardLink(*key));
            ConfirmComposition();
        }
    }
    const bool cancel_composition_key =
        native_input_active && state->composition.Active() && IsKeyPressed(ImGuiKey_Escape, false);
    if (native_input_active) {
        const auto& queued_context =
            composition_input.empty() ? input_context : composition_input.back().context;
        if (const auto settled = Libraries::Ime::GetImeExternalKeyboardContext(true);
            settled && settled != queued_context) {
            composition_input.push_back({{}, settled});
        }
    }
    const bool imgui_typing_mode_active =
        native_input_active || request_input_focus || pending_input_selection_apply;
    const bool ps4_typing_mode_active = !imgui_typing_mode_active;
    const VirtualPadSnapshot virtual_pad =
        extended_param && True(extended_param->disable_device & OrbisImeDisableDevice::CONTROLLER)
            ? VirtualPadSnapshot{}
            : ReadVirtualPadSnapshot(ime_param->user_id, io.DeltaTime, !ps4_typing_mode_active);

    const bool use_over2k =
        (ime_param->option & OrbisImeOption::USE_OVER_2K_COORDINATES) != OrbisImeOption::DEFAULT;
    const auto viewport = Libraries::Ime::ComputeImeViewportMetrics(use_over2k);
    panel_position = ReprojectImePanelPosition(panel_position, panel_viewport, viewport);
    panel_viewport = viewport;
    const float scale_x = viewport.scale_x;
    const float scale_y = viewport.scale_y;

    const u32 panel_req_w = requested_panel_width;
    u32 panel_req_h = requested_panel_height;

    if (hide_keypanel) {
        const u32 reduction = 316U * (use_over2k ? 2U : 1U);
        panel_req_h -= std::min(panel_req_h, reduction);
    }

    ImVec2 window_size{};
    if (panel_req_w > 0 && panel_req_h > 0) {
        window_size = {panel_req_w * scale_x, panel_req_h * scale_y};
        window_size.y =
            ComputeImeRawPanelHeight(window_size.y, ime_param->type == OrbisImeType::Number,
                                     True(ime_param->option & OrbisImeOption::MULTILINE),
                                     direct_input_enabled, hide_keypanel);
    } else {
        window_size = {std::min(std::max(0.0f, viewport.size.x - 40.0f), 640.0f),
                       std::min(std::max(0.0f, viewport.size.y - 40.0f), 420.0f)};
        window_size.x = std::max(window_size.x, 320.0f);
        window_size.y = std::max(window_size.y, 240.0f);
    }

    float pos_x = viewport.offset.x + ime_param->posx * scale_x;
    float pos_y = viewport.offset.y + ime_param->posy * scale_y;
    if (ime_param->horizontal_alignment == OrbisImeHorizontalAlignment::Center) {
        pos_x -= window_size.x * 0.5f;
    } else if (ime_param->horizontal_alignment == OrbisImeHorizontalAlignment::Right) {
        pos_x -= window_size.x;
    }
    if (ime_param->vertical_alignment == OrbisImeVerticalAlignment::Center) {
        pos_y -= window_size.y * 0.5f;
    } else if (ime_param->vertical_alignment == OrbisImeVerticalAlignment::Bottom) {
        pos_y -= window_size.y;
    }
    const float min_x = viewport.offset.x;
    const float max_x = viewport.offset.x + std::max(0.0f, viewport.size.x - window_size.x);
    const float min_y = viewport.offset.y;
    const float max_y = viewport.offset.y + std::max(0.0f, viewport.size.y - window_size.y);
    const bool adjust_position =
        False(ime_param->option & OrbisImeOption::DISABLE_POSITION_ADJUSTMENT);
    if (adjust_position) {
        pos_x = std::clamp(pos_x, min_x, max_x);
        pos_y = std::clamp(pos_y, min_y, max_y);
    }

    const bool panel_position_locked = True(ime_param->option & OrbisImeOption::FIXED_POSITION);
    if (!panel_position_initialized) {
        panel_position = {pos_x, pos_y};
        panel_position_initialized = true;
    }
    if (panel_position_locked) {
        panel_position = {pos_x, pos_y};
        panel_drag_active = false;
    } else {
        if (!ps4_typing_mode_active || language_picker.IsVisible()) {
            panel_drag_active = false;
        } else {
            const ImVec2 mouse_pos = io.MousePos;
            const bool mouse_over_panel = mouse_pos.x >= panel_position.x &&
                                          mouse_pos.x <= (panel_position.x + window_size.x) &&
                                          mouse_pos.y >= panel_position.y &&
                                          mouse_pos.y <= (panel_position.y + window_size.y);
            if (!panel_drag_active && IsMouseClicked(ImGuiMouseButton_Left, false) &&
                mouse_over_panel) {
                panel_drag_active = true;
            }
            if (panel_drag_active) {
                if (IsMouseDown(ImGuiMouseButton_Left)) {
                    panel_position.x += io.MouseDelta.x;
                    panel_position.y += io.MouseDelta.y;
                } else {
                    panel_drag_active = false;
                }
            }
            const ImVec2 right_stick_delta = virtual_pad.panel_delta;
            panel_position.x += right_stick_delta.x;
            panel_position.y += right_stick_delta.y;
        }
    }
    if (state->geometry_dirty && !panel_position_locked && adjust_position) {
        state->geometry_dirty = false;
        const auto& caret = state->caret_geometry;
        const ImVec2 caret_position{viewport.offset.x + caret.x * scale_x,
                                    viewport.offset.y + caret.y * scale_y};
        if (ImRect(panel_position, panel_position + window_size).Contains(caret_position)) {
            panel_position.y = caret_position.y + caret.height * scale_y;
            if (panel_position.y > max_y) {
                panel_position.y = caret_position.y - window_size.y;
            }
        }
        for (const auto& geometry : state->text_geometry) {
            const ImRect area{{viewport.offset.x + geometry.x * scale_x,
                               viewport.offset.y + geometry.y * scale_y},
                              {viewport.offset.x + (geometry.x + geometry.width) * scale_x,
                               viewport.offset.y + (geometry.y + geometry.height) * scale_y}};
            if (geometry.width && geometry.height &&
                area.Overlaps(ImRect(panel_position, panel_position + window_size))) {
                panel_position.y = area.Max.y <= max_y ? area.Max.y : area.Min.y - window_size.y;
            }
        }
    }
    if (adjust_position) {
        panel_position.x = std::clamp(panel_position.x, min_x, max_x);
        panel_position.y = std::clamp(panel_position.y, min_y, max_y);
    }
    state->panel_layout.posx = (panel_position.x - viewport.offset.x) / scale_x;
    state->panel_layout.posy = (panel_position.y - viewport.offset.y) / scale_y;
    state->panel_layout.horizontal_alignment = OrbisImeHorizontalAlignment::Left;
    state->panel_layout.vertical_alignment = OrbisImeVerticalAlignment::Top;
    state->panel_layout.width = panel_req_w;
    state->panel_layout.height = panel_req_h;

    SetNextWindowPos(panel_position);
    SetNextWindowSize(window_size);
    SetNextWindowDockID(0, ImGuiCond_Always);
    SetNextWindowCollapsed(false);

    if (first_render || !io.NavActive) {
        SetNextWindowFocus();
    }

    ImGuiWindowFlags window_flags =
        ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoSavedSettings |
        ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse |
        ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoDocking;
    window_flags |= ImGuiWindowFlags_NoNavInputs;
    if (Begin("IME##Ime", nullptr, window_flags)) {
        Libraries::Ime::LockImeWindowScroll();
        KeepNavHighlight();
        DrawPrettyBackground();
        const Libraries::Ime::ImePanelMetricsConfig metrics_cfg{
            .panel_w = window_size.x,
            .panel_h = window_size.y,
            .multiline = True(ime_param->option & OrbisImeOption::MULTILINE),
            .show_title = false,
            .show_input = direct_input_enabled,
            .raw_panel = true,
            .numeric = ime_param->type == OrbisImeType::Number,
            .hide_keyboard = hide_keypanel,
            .base_font_size = GetFontSize(),
            .window_pos = GetWindowPos(),
        };
        const Libraries::Ime::ImePanelMetrics metrics =
            Libraries::Ime::ComputeImePanelMetrics(metrics_cfg);
        if (hide_keypanel && !direct_input_enabled) {
            SetNextFrameWantCaptureKeyboard(true);
            auto& platform_ime = GetCurrentContext()->PlatformImeData;
            platform_ime.WantVisible = platform_ime.WantTextInput = true;
            platform_ime.InputPos = metrics.predict_pos;
            platform_ime.InputLineHeight = GetFontSize();
            platform_ime.ViewportId = GetWindowViewport()->ID;
        }

        const bool controller_shortcuts_disabled =
            extended_param &&
            True(extended_param->disable_device & OrbisImeDisableDevice::CONTROLLER);
        const bool allow_osk_shortcuts =
            ps4_typing_mode_active && !controller_shortcuts_disabled && !hide_keypanel;
        const OskPadInputFrame panel_input = ComputeOskPadInputFrame(
            virtual_pad, allow_osk_shortcuts, first_render || resumed, panel_pad_state);

        const OskVirtualPadInputView virtual_pad_input(panel_input, io);
        const bool cross_down = panel_input.cross_down;
        const bool panel_activate_pressed_raw = panel_input.panel_activate_pressed_raw;
        const bool panel_activate_repeat_raw = panel_input.panel_activate_repeat_raw;
        const bool nav_left = panel_input.nav_left;
        const bool nav_right = panel_input.nav_right;
        const bool nav_up = panel_input.nav_up;
        const bool nav_down = panel_input.nav_down;
        const bool nav_left_repeat = panel_input.nav_left_repeat;
        const bool nav_right_repeat = panel_input.nav_right_repeat;
        const bool nav_up_repeat = panel_input.nav_up_repeat;
        const bool virtual_control_input = panel_input.virtual_control_input;
        const bool osk_control_input = panel_input.osk_control_input;

        const bool raw_osk_control_input = panel_input.raw_osk_control_input;
        const bool keyboard_yielded = native_input_active && raw_osk_control_input &&
                                      !request_input_focus && !pending_input_selection_apply;
        if (keyboard_yielded) {
            native_input_active = false;
            request_input_focus = false;
            pending_input_selection_apply = false;
            ImGui::ClearActiveID();
        }
        if (!hide_keypanel && !controller_shortcuts_disabled &&
            (keyboard_yielded || osk_control_input)) {
            state->UseInputDevice(OrbisImeDeviceType::Controller);
        }
        const double nav_now = ImGui::GetTime();
        const bool cancel_shortcut_pressed =
            allow_osk_shortcuts &&
            virtual_pad_input.Pressed(Libraries::Pad::OrbisPadButtonDataOffset::Circle);
        const ImVec2 mouse_delta = ImGui::GetIO().MouseDelta;
        const bool pointer_input = IsMouseClicked(ImGuiMouseButton_Left, false) ||
                                   IsMouseClicked(ImGuiMouseButton_Right, false) ||
                                   IsMouseClicked(ImGuiMouseButton_Middle, false) ||
                                   (mouse_delta.x != 0.0f || mouse_delta.y != 0.0f);
        if (pointer_input && !gyro_pointer.active) {
            pointer_navigation_active = true;
        }
        if (nav_left || nav_right || nav_up || nav_down || !allow_osk_shortcuts ||
            True(kb_layout_selection.ext_options & OrbisImeExtOption::DISABLE_POINTER)) {
            gyro_pointer.active = false;
        }
        if (osk_control_input || gyro_pointer.active) {
            pointer_navigation_active = false;
        }
        if (native_input_active && virtual_control_input && !request_input_focus &&
            !pending_input_selection_apply) {
            native_input_active = false;
            ImGui::ClearActiveID();
        }
        if (!accept_armed) {
            if (!cross_down) {
                accept_armed = true;
            }
        }
        const bool panel_activate_pressed =
            allow_osk_shortcuts && accept_armed &&
            (panel_activate_pressed_raw || panel_activate_repeat_raw);

        using SelectionIndex = ImeSelectionGridIndex;
        const auto display_selection = language_picker.Preview(kb_layout_selection);
        const auto& selected_kb_layout = Libraries::Ime::GetImeKeyboardLayout(display_selection);
        const bool nav_layout_changed =
            nav_layout_selection_initialized &&
            (last_nav_layout_selection.family != kb_layout_selection.family ||
             last_nav_layout_selection.case_state != kb_layout_selection.case_state ||
             last_nav_layout_selection.page != kb_layout_selection.page ||
             last_nav_layout_selection.language != kb_layout_selection.language ||
             last_nav_layout_selection.variant != kb_layout_selection.variant ||
             last_nav_layout_selection.full_width != kb_layout_selection.full_width);
        if (nav_layout_changed) {
            ResetImeEdgeWrapHold(panel_vertical_nav_state);
        }
        last_nav_layout_selection = kb_layout_selection;
        nav_layout_selection_initialized = true;
        const int keyboard_min_col = 0;
        const int keyboard_min_row = 0;
        const int keyboard_cols = std::max(1, static_cast<int>(selected_kb_layout.cols));
        const int keyboard_rows = std::max(1, static_cast<int>(selected_kb_layout.rows));
        const int keyboard_max_col = keyboard_cols - 1;
        const int keyboard_max_row = keyboard_rows - 1;

        const auto& top_layout_cfg = Libraries::Ime::GetImeTopPanelLayoutConfig(display_selection);
        const int top_panel_row =
            SelectionIndex::PanelTopRowFromConfig(static_cast<int>(top_layout_cfg.row));
        const int top_panel_rows =
            SelectionIndex::PanelTopRowsFromConfig(static_cast<int>(top_layout_cfg.row_span));
        const int keyboard_panel_min_row =
            SelectionIndex::PanelKeyboardMinRowForTopPanel(top_panel_row, top_panel_rows);
        const int keyboard_panel_max_row = SelectionIndex::PanelKeyboardMaxRowForKeyboardRows(
            keyboard_rows, top_panel_row, top_panel_rows);
        const auto& top_nav = Libraries::Ime::GetImeTopPanelNavigation(display_selection);
        const auto set_top_selection = [&](PanelSelectionTarget target, int preferred_col) {
            panel_selection = target;
            top_virtual_col = top_nav.ClampColumn(target, preferred_col);
        };
        const bool menu_modal =
            edit_menu_popup != EditMenuPopup::None || language_picker.IsVisible();
        const int keyboard_row_before_panel_nav_raw =
            (pending_keyboard_row >= keyboard_min_row && pending_keyboard_row <= keyboard_max_row)
                ? pending_keyboard_row
                : last_keyboard_selected_row;
        const int keyboard_col_before_panel_nav_raw =
            (pending_keyboard_col >= keyboard_min_col && pending_keyboard_col <= keyboard_max_col)
                ? pending_keyboard_col
                : last_keyboard_selected_col;
        const int keyboard_row_before_panel_nav =
            std::clamp(keyboard_row_before_panel_nav_raw, keyboard_min_row, keyboard_max_row);
        const int keyboard_col_before_panel_nav =
            std::clamp(keyboard_col_before_panel_nav_raw, keyboard_min_col, keyboard_max_col);
        bool entered_top_from_keyboard = false;
        const auto move_keyboard_edge_to_top = [&](int keyboard_col) {
            const int top_col = top_nav.KeyboardToTopColumn(keyboard_col, keyboard_cols);
            const int element_idx = top_nav.ElementIndexForColumn(top_col);
            if (element_idx >= 0) {
                const auto& element = top_nav.GetElement(element_idx);
                set_top_selection(element.target, top_col);
            } else {
                const auto& first_element = top_nav.GetElement(0);
                set_top_selection(first_element.target, first_element.min_col);
            }
            ResetImeEdgeWrapHold(panel_vertical_nav_state);
            entered_top_from_keyboard = true;
        };
        if (!menu_modal && !text_select_mode && !pointer_navigation_active &&
            panel_selection == PanelSelectionTarget::Keyboard &&
            Libraries::Ime::ShouldEnterImeTopPanel(
                selected_kb_layout, keyboard_row_before_panel_nav, keyboard_col_before_panel_nav,
                panel_input, panel_vertical_nav_state, nav_now)) {
            move_keyboard_edge_to_top(keyboard_col_before_panel_nav);
        }

        SetWindowFontScale(std::max(viewport.ui_scale, metrics.input_font_scale));
        const bool input_hovered = DrawInputText(metrics, pointer_navigation_active && !menu_modal);
        const bool input_selected = metrics.input_h > 0.0f && pointer_navigation_active &&
                                    (input_hovered || native_input_active);
        const bool input_clicked = pointer_navigation_active && input_hovered &&
                                   IsMouseClicked(ImGuiMouseButton_Left, false);
        static std::array<Libraries::Ime::SelectorFadeState, 3> selector_fade_states;
        const auto draw_selector = [&](PanelSelectionTarget target, ImVec2 pos, ImVec2 size,
                                       bool selected, bool pulse_triggered) {
            const ImDrawFlags corners =
                target == PanelSelectionTarget::Prediction ? ImDrawFlags_RoundCornersLeft
                : target == PanelSelectionTarget::Close    ? ImDrawFlags_RoundCornersRight
                                                           : ImDrawFlags_RoundCornersAll;
            Libraries::Ime::DrawImePanelSelector(
                selector_fade_states[static_cast<std::size_t>(target)], pos, size,
                target == PanelSelectionTarget::Input
                    ? metrics.corner_radius
                    : std::max(0.0f, GetStyle().WindowRounding - 1.5f),
                selected, pulse_triggered, corners);
        };
        draw_selector(PanelSelectionTarget::Input, metrics.input_pos_screen, metrics.input_size,
                      input_selected,
                      input_clicked || (panel_selection == PanelSelectionTarget::Input &&
                                        panel_activate_pressed_raw));

        auto* draw = GetWindowDrawList();
        const ImU32 pane_bg = ImeColorToImU32(style_config.color_base);
        Libraries::Ime::DrawImeTopPanelBackground(metrics.predict_pos, metrics.predict_size,
                                                  pane_bg, ImDrawFlags_RoundCornersLeft);
        SetCursorScreenPos(metrics.predict_pos);
        PushID("##ImePredict");
        PushItemFlag(ImGuiItemFlags_NoNav, !native_input_active);
        if (!language_picker.IsVisible()) {
            InvisibleButton("##ImePredict", metrics.predict_size);
        }
        PopItemFlag();
        const bool prediction_clicked = !language_picker.IsVisible() &&
                                        IsMouseClicked(ImGuiMouseButton_Left, false) &&
                                        IsItemHovered();
        const int prediction_element_idx =
            top_nav.ElementIndexForTarget(PanelSelectionTarget::Prediction);
        if (pointer_navigation_active && prediction_clicked && prediction_element_idx >= 0) {
            const auto& prediction_element = top_nav.GetElement(prediction_element_idx);
            set_top_selection(PanelSelectionTarget::Prediction,
                              SelectionIndex::GridColumnFromX(
                                  io.MousePos.x, metrics.predict_pos.x, metrics.predict_size.x,
                                  prediction_element.min_col, prediction_element.max_col));
        }
        PopID();
        draw_selector(PanelSelectionTarget::Prediction, metrics.predict_pos, metrics.predict_size,
                      panel_selection == PanelSelectionTarget::Prediction,
                      prediction_clicked || (panel_selection == PanelSelectionTarget::Prediction &&
                                             panel_activate_pressed_raw));
        const bool close_pressed = Libraries::Ime::DrawImeCloseButton(
            "##ImeClose", metrics, style_config, native_input_active);
        const bool close_clicked = IsMouseClicked(ImGuiMouseButton_Left, false) && IsItemHovered();
        const int close_element_idx = top_nav.ElementIndexForTarget(PanelSelectionTarget::Close);
        if (pointer_navigation_active && close_clicked && close_element_idx >= 0) {
            const auto& close_element = top_nav.GetElement(close_element_idx);
            set_top_selection(PanelSelectionTarget::Close, close_element.min_col);
        }
        const bool close_nav_selected = panel_selection == PanelSelectionTarget::Close;

        SetCursorScreenPos(metrics.kb_pos);

        bool entered_keyboard_from_top = false;
        const auto move_top_navigation = [&](int dir_x, int dir_y) {
            const PanelSelectionTarget current = panel_selection;
            int col = top_nav.ClampColumn(current, top_virtual_col);
            int origin_element_idx = top_nav.ElementIndexForColumn(col);
            if (origin_element_idx < 0) {
                origin_element_idx = top_nav.ElementIndexForTarget(current);
            }

            if (dir_x != 0 && origin_element_idx >= 0) {
                const bool repeat = dir_x < 0 ? nav_left_repeat : nav_right_repeat;
                if (const auto next_col = Libraries::Ime::FindImeTopPanelNavigationColumn(
                        top_nav, col, origin_element_idx, dir_x, repeat, panel_vertical_nav_state,
                        nav_now)) {
                    const auto& next_element =
                        top_nav.GetElement(top_nav.ElementIndexForColumn(*next_col));
                    set_top_selection(next_element.target, *next_col);
                    Libraries::Ime::ResetImeEdgeWrapHold(panel_vertical_nav_state);
                }
                return;
            }

            if (origin_element_idx >= 0) {
                if (dir_y > 0) {
                    pending_keyboard_row = SelectionIndex::PanelToKeyboardRow(
                        keyboard_panel_min_row, keyboard_rows, top_panel_row, top_panel_rows);
                    pending_keyboard_col = top_nav.TopToKeyboardColumn(col, keyboard_cols);
                    panel_selection = PanelSelectionTarget::Keyboard;
                    entered_keyboard_from_top = true;
                    ResetImeEdgeWrapHold(panel_vertical_nav_state);
                    return;
                }
                if (dir_y < 0) {
                    if (ShouldDelayImeEdgeWrap(panel_vertical_nav_state, dir_y, 0, nav_up_repeat,
                                               true, nav_now, kPanelEdgeWrapHoldDelaySec)) {
                        return;
                    }
                    pending_keyboard_row = SelectionIndex::PanelToKeyboardRow(
                        keyboard_panel_max_row, keyboard_rows, top_panel_row, top_panel_rows);
                    pending_keyboard_col = top_nav.TopToKeyboardColumn(col, keyboard_cols);
                    panel_selection = PanelSelectionTarget::Keyboard;
                    entered_keyboard_from_top = true;
                    ResetImeEdgeWrapHold(panel_vertical_nav_state);
                    return;
                }
            }
        };
        if (!menu_modal && !text_select_mode && !pointer_navigation_active &&
            !entered_top_from_keyboard && panel_selection != PanelSelectionTarget::Keyboard) {
            if (nav_left) {
                move_top_navigation(-1, 0);
            } else if (nav_right) {
                move_top_navigation(1, 0);
            } else if (nav_up) {
                move_top_navigation(0, -1);
            } else if (nav_down) {
                move_top_navigation(0, 1);
            }
        }

        bool accept_pressed = false;
        const auto text_length_utf16 = [&]() {
            const char* text = state->current_text.begin();
            const int byte_len = static_cast<int>(state->current_text.size());
            return Utf16CountFromUtf8Range(text, text ? (text + byte_len) : nullptr);
        };
        const auto apply_selection_state = [&](bool notify = true) {
            const int len = text_length_utf16();
            const int caret = std::clamp(
                (text_select_focus_utf16 >= 0)
                    ? text_select_focus_utf16
                    : ((state->caret_index >= 0) ? state->caret_index : input_cursor_utf16),
                0, len);
            const int anchor =
                text_select_mode ? std::clamp(text_select_anchor_utf16, 0, len) : caret;
            const int focus =
                text_select_mode ? std::clamp(text_select_focus_utf16, 0, len) : caret;
            const char* text = state->current_text.begin();
            const int anchor_byte = Utf8ByteIndexFromUtf16Index(text ? text : "", anchor);
            const int focus_byte = Utf8ByteIndexFromUtf16Index(text ? text : "", focus);
            input_cursor_utf16 = focus;
            input_cursor_byte = focus_byte;
            input_selection_start_byte = std::min(anchor_byte, focus_byte);
            input_selection_end_byte = std::max(anchor_byte, focus_byte);
            const u32 selection_start = static_cast<u32>(std::min(anchor, focus));
            const u32 selection_size = static_cast<u32>(std::abs(anchor - focus));
            const bool selection_changed = state->selection_index != selection_start ||
                                           state->selection_length != selection_size;
            state->selection_index = selection_start;
            state->selection_length = selection_size;
            if (selection_changed && notify) {
                OrbisImeEvent event{};
                event.id = OrbisImeEventId::UpdateText;
                event.param.text.caret_index = focus;
                event.param.text.area_num = 1;
                event.param.text.text_area[0].mode = OrbisImeTextAreaMode::Edit;
                state->SendEvent(&event, false);
            }
            state->caret_index = focus;
            state->caret_byte_index = focus_byte;
            state->caret_dirty = native_input_active;
            if (native_input_active) {
                pending_input_selection_apply = true;
                request_input_focus = true;
            } else {
                pending_input_selection_apply = false;
                request_input_focus = false;
            }
        };
        const auto apply_text_edit = [&](int start_utf16, int end_utf16, const char* insert_utf8,
                                         char16_t input_character = 0) {
            ConfirmComposition();
            const std::string current = state->current_text.to_string();
            const char* current_text = current.c_str();
            const int len_utf16 = Utf16CountFromUtf8Range(
                current_text, current_text + static_cast<int>(current.size()));
            const int start = std::clamp(start_utf16, 0, len_utf16);
            const int end = std::clamp(end_utf16, start, len_utf16);
            const int removed_utf16 = end - start;
            const int available_utf16 =
                static_cast<int>(state->max_text_length) - (len_utf16 - removed_utf16);

            const std::string insert_clamped = BoundImeInsertion(
                insert_utf8, available_utf16, metrics_cfg.multiline,
                ime_param->type == OrbisImeType::Number, ime_param->type,
                (static_cast<u32>(ime_param->option) & InternalOption::EnableTab) != 0,
                state->input_languages);
            if (insert_clamped.empty() && (removed_utf16 == 0 || (insert_utf8 && *insert_utf8))) {
                return false;
            }

            const int start_byte = Utf8ByteIndexFromUtf16Index(current_text, start);
            const int end_byte = Utf8ByteIndexFromUtf16Index(current_text, end);
            std::string updated{};
            updated.reserve(current.size() - static_cast<std::size_t>(end_byte - start_byte) +
                            insert_clamped.size());
            updated.append(current, 0, static_cast<std::size_t>(start_byte));
            updated.append(insert_clamped);
            updated.append(current, static_cast<std::size_t>(end_byte), std::string::npos);

            const int inserted_utf16 = Utf16CountFromUtf8Range(
                insert_clamped.c_str(),
                insert_clamped.c_str() + static_cast<int>(insert_clamped.size()));
            if (input_character && (inserted_utf16 != 1 || insert_clamped != insert_utf8)) {
                input_character = 0;
            }
            if (removed_utf16 != 0 && inserted_utf16 != 0) {
                auto remaining = state->CurrentText();
                remaining.erase(start, removed_utf16);
                state->selection_length = 0;
                state->SendTextEvent(start, start, -removed_utf16, std::move(remaining),
                                     input_character);
            }
            state->current_text.FromString(updated);
            const int new_caret_utf16 = start + inserted_utf16;
            text_select_mode = false;
            text_select_anchor_utf16 = new_caret_utf16;
            text_select_focus_utf16 = new_caret_utf16;
            apply_selection_state(false);
            state->SendTextEvent(input_cursor_utf16, start,
                                 inserted_utf16 != 0 ? inserted_utf16 : -removed_utf16,
                                 state->CurrentText(), input_character);
            return true;
        };
        const auto selection_utf16_range = [&]() {
            const auto osk_selection =
                text_select_mode
                    ? std::optional{std::pair{text_select_anchor_utf16, text_select_focus_utf16}}
                    : std::nullopt;
            return Libraries::Ime::ResolveImeSelectionRange(
                state->current_text.begin(), static_cast<int>(state->current_text.size()),
                state->caret_index, {input_selection_start_byte, input_selection_end_byte},
                osk_selection);
        };
        const auto insert_text_at_caret = [&](const char* suffix) {
            const auto [sel_start, sel_end] = selection_utf16_range();
            return apply_text_edit(sel_start, sel_end, suffix);
        };
        const auto backspace_at_caret = [&]() {
            const auto [sel_start, sel_end] = selection_utf16_range();
            if (sel_end > sel_start) {
                return apply_text_edit(sel_start, sel_end, "");
            }
            if (sel_end <= 0) {
                return false;
            }
            const int prev_utf16 =
                Libraries::Ime::PreviousImeCharacter(state->current_text.begin(), sel_end);
            return apply_text_edit(prev_utf16, sel_end, "");
        };
        const auto clear_all_text = [&]() {
            const int len = text_length_utf16();
            if (len <= 0) {
                return false;
            }
            return apply_text_edit(0, len, "");
        };

        const auto kb_layout = Libraries::Ime::BuildImeKeyboardGridLayout(
            metrics, selected_kb_layout, metrics.key_gap);

        const bool gyro_input = gyro_pointer.active && !hide_keypanel && !menu_modal &&
                                !text_select_mode && !language_picker.IsVisible();
        Libraries::Ime::ImeKbDrawParams kb_params{};
        if (gyro_input) {
            kb_params.gyro_pointer =
                gyro_pointer.Aim(kb_layout, metrics, io, virtual_pad.angular_velocity);
            panel_selection = PanelSelectionTarget::Keyboard;
        }
        const bool aiming_above_keys =
            kb_params.gyro_pointer && kb_params.gyro_pointer->y < kb_layout.pos.y;
        const bool close_selected =
            gyro_input ? aiming_above_keys &&
                             ImRect(metrics.close_pos, metrics.close_pos + metrics.close_size)
                                 .Contains(*kb_params.gyro_pointer)
                       : close_nav_selected;
        const bool close_activated =
            !menu_modal && close_selected && panel_activate_pressed && panel_activate_pressed_raw;
        draw_selector(PanelSelectionTarget::Close, metrics.close_pos, metrics.close_size,
                      close_selected, close_clicked || close_activated);
        bool cancel_pressed = close_pressed || cancel_shortcut_pressed || close_activated;

        kb_params.selection = display_selection;
        kb_params.layout_model = &selected_kb_layout;
        kb_params.enter_label = ime_param->enter_label;
        kb_params.show_selection_highlight = !aiming_above_keys && !language_picker.IsVisible() &&
                                             panel_selection == PanelSelectionTarget::Keyboard;
        kb_params.allow_nav_input = allow_osk_shortcuts && !menu_modal && !text_select_mode &&
                                    (panel_selection == PanelSelectionTarget::Keyboard) &&
                                    !entered_keyboard_from_top;
        kb_params.allow_activate_input = allow_osk_shortcuts && accept_armed && !menu_modal &&
                                         !text_select_mode && !aiming_above_keys &&
                                         (panel_selection == PanelSelectionTarget::Keyboard);
        kb_params.allow_pointer_input = !menu_modal;
        ApplyOskPanelNavToKeyboardParams(kb_params, allow_osk_shortcuts, panel_input);
        kb_params.external_activate_pressed = panel_activate_pressed;
        kb_params.external_activate_repeat =
            allow_osk_shortcuts && accept_armed && panel_activate_repeat_raw;
        kb_params.reset_nav_state = !keyboard_grid_rendered || nav_layout_changed;
        kb_params.requested_selected_row = pending_keyboard_row;
        kb_params.requested_selected_col = pending_keyboard_col;
        ApplyImeStyleToKeyboardDrawParams(style_config, kb_params);
        pending_keyboard_row = -1;
        pending_keyboard_col = -1;

        Libraries::Ime::ImeKbDrawState kb_state{};
        SetWindowFontScale(metrics.key_font_scale);
        if (!hide_keypanel && !language_picker.IsVisible()) {
            Libraries::Ime::DrawImeKeyboardGrid(kb_layout, kb_params, kb_state);
            keyboard_grid_rendered = true;
        }
        SetWindowFontScale(metrics.input_font_scale);
        if (kb_state.selected_row >= 0 && kb_state.selected_col >= 0) {
            last_keyboard_selected_row = kb_state.selected_row;
            last_keyboard_selected_col = kb_state.selected_col;
        }
        if (pointer_navigation_active && kb_state.clicked) {
            panel_selection = PanelSelectionTarget::Keyboard;
        }

        const auto prepare_composition = [&](Libraries::Ime::ImeKbVariant variant,
                                             std::optional<u32> mode) {
            auto& composition = state->composition;
            if (composition.Variant() != variant) {
                ConfirmComposition();
                if (ime_param->type == OrbisImeType::Default &&
                    False(ime_param->option & OrbisImeOption::PASSWORD)) {
                    composition.Configure(
                        variant, EmulatorSettings.GetImeDictionaryDir(),
                        True(ime_param->option & OrbisImeOption::EXPANDED_PREEDIT_BUFFER),
                        application_dictionary,
                        extended_param &&
                            True(extended_param->option &
                                 OrbisImeExtOption::ADDITIONAL_DICTIONARY_PRIORITY_MODE));
                }
            }
            if (mode && composition.ExternalMode() && composition.SetExternalMode(*mode)) {
                UpdateComposition();
            }
        };
        const auto insert_composed_text =
            [&](const char* input,
                std::optional<Libraries::Ime::ImeKeyboardContext> external = {}) {
                const auto variant = external ? external->variant : kb_layout_selection.variant;
                const std::optional<u32> external_mode =
                    external ? std::optional<u32>{external->mode} : std::nullopt;
                prepare_composition(variant, external_mode);
                bool changed = false;
                if (!input) {
                    return false;
                }
                for (const char* p = input; *p;) {
                    unsigned int character = 0;
                    const int bytes = ImTextCharFromUtf8(&character, p, nullptr);
                    if (bytes <= 0) {
                        break;
                    }
                    const bool single_character = p == input && p[bytes] == '\0';
                    std::string part(p, bytes);
                    p += bytes;

                    auto& composition = state->composition;
                    const auto [start, end] = selection_utf16_range();
                    if (part == " " && composition.Active()) {
                        if (composition.Korean()) {
                            ConfirmComposition();
                        } else {
                            if (composition.Cycle(1)) {
                                UpdateComposition();
                            }
                            changed = true;
                            continue;
                        }
                    }
                    if ((external || kb_layout_selection.family == ImeKbLayoutFamily::Alphabet) &&
                        (external_mode ? composition.AcceptsExternal(part, *external_mode)
                                       : composition.Accepts(part))) {
                        if (composition.Active() &&
                            (start != composition.Caret() || end != start ||
                             composition.ExternalMode() != (external_mode))) {
                            ConfirmComposition();
                        }
                        if (composition.Insert(state->current_text.to_string(), start, end, part,
                                               static_cast<int>(state->max_text_length),
                                               external_mode)) {
                            UpdateComposition();
                            changed = true;
                        }
                    } else {
                        const bool preedit = composition.Active();
                        const bool at_preedit_end =
                            preedit && start == end && start == composition.Caret();
                        ConfirmComposition();
                        const auto text = external_mode ? Libraries::Ime::TransformImeExternalText(
                                                              part, variant, *external_mode, false)
                                                        : part;
                        const char16_t input_character = single_character && !preedit &&
                                                                 character <= 0xffff &&
                                                                 text == part && !ime_param->filter
                                                             ? static_cast<char16_t>(character)
                                                             : 0;
                        changed |= at_preedit_end
                                       ? insert_text_at_caret(text.c_str())
                                       : apply_text_edit(start, end, text.c_str(), input_character);
                    }
                }
                return changed;
            };
        const auto backspace_composition = [&]() {
            auto [first, last] = selection_utf16_range();
            if (state->composition.Active() &&
                (first != state->composition.Caret() || last != first)) {
                ConfirmComposition();
                if (first == last && first > 0) {
                    first =
                        Libraries::Ime::PreviousImeCharacter(state->current_text.begin(), first);
                }
                (void)apply_text_edit(first, last, "");
                return;
            }
            if (state->composition.Active()) {
                state->composition.Backspace();
                if (state->composition.Reading().empty()) {
                    CancelComposition();
                } else {
                    UpdateComposition();
                }
            } else {
                (void)backspace_at_caret();
            }
        };
        if (hide_keypanel && !direct_input_enabled) {
            if (IsKeyPressed(ImGuiKey_Backspace) && !state->composition.Active()) {
                auto input = state->BindKeyboardLink(FindKeyboardLink(ImGuiKey_Backspace));
                (void)backspace_at_caret();
            }
            const bool enter =
                IsKeyPressed(ImGuiKey_Enter, false) || IsKeyPressed(ImGuiKey_KeypadEnter, false);
            native_newline_pressed = enter && kb_layout_selection.multiline && io.KeyAlt;
            native_accept_pressed = enter && !native_newline_pressed;
            if (!state->composition.Active()) {
                constexpr std::array keys{ImGuiKey_LeftArrow, ImGuiKey_RightArrow, ImGuiKey_UpArrow,
                                          ImGuiKey_DownArrow};
                constexpr std::array directions{
                    OrbisImeCaretMovementDirection::Left, OrbisImeCaretMovementDirection::Right,
                    OrbisImeCaretMovementDirection::Up, OrbisImeCaretMovementDirection::Down};
                for (std::size_t i = 0; i < keys.size(); ++i) {
                    if (IsKeyPressed(keys[i])) {
                        auto input = state->BindKeyboardLink(FindKeyboardLink(keys[i]));
                        RequestCaretMove(directions[i], io.KeyShift);
                    }
                }
            }
        }
        ImeKeyboardLink method_key;
        if (!composition_input.empty()) {
            for (const auto& input : std::exchange(composition_input, {})) {
                auto source = state->BindKeyboardLink(input.link);
                if (input.context) {
                    if (input_context != input.context) {
                        method_key = input.link;
                    }
                    if (input.text.empty()) {
                        prepare_composition(input.context->variant, input.context->mode);
                    }
                    input_context = input.context;
                }
                if (!input.text.empty()) {
                    (void)insert_composed_text(input.text.c_str(), input.context);
                }
            }
        }
        if (native_input_active && state->composition.Active()) {
            if (IsKeyPressed(ImGuiKey_Backspace)) {
                auto input = state->BindKeyboardLink(FindKeyboardLink(ImGuiKey_Backspace));
                backspace_composition();
            }
            constexpr std::array keys{ImGuiKey_DownArrow, ImGuiKey_RightArrow, ImGuiKey_UpArrow,
                                      ImGuiKey_LeftArrow};
            const auto key =
                std::ranges::find_if(keys, [](ImGuiKey key) { return IsKeyPressed(key); });
            if (key != keys.end()) {
                auto input = state->BindKeyboardLink(FindKeyboardLink(*key));
                const int direction =
                    *key == ImGuiKey_DownArrow || *key == ImGuiKey_RightArrow ? 1 : -1;
                if (state->composition.Cycle(direction)) {
                    UpdateComposition();
                }
            }
        }
        if (state->composition.Active() && panel_selection == PanelSelectionTarget::Prediction) {
            if (nav_left || nav_right) {
                if (state->composition.Cycle(nav_left ? -1 : 1)) {
                    UpdateComposition();
                }
            }
            if (panel_activate_pressed_raw) {
                ConfirmComposition(std::max(0, state->composition.Selected()));
            }
        }

        const auto consume_temporary_uppercase = [&](bool typed_character) {
            if (typed_character && kb_layout_selection.case_state == ImeKbCaseState::Upper) {
                kb_layout_selection.case_state = ImeKbCaseState::Lower;
            }
        };
        const auto has_clipboard_text = [&]() {
            if (True(ime_param->option & OrbisImeOption::DISABLE_COPY_PASTE)) {
                return false;
            }
            const char* text = ImGui::GetClipboardText();
            return text && text[0] != '\0';
        };
        const auto get_selection_byte_range = [&]() {
            const int text_len = static_cast<int>(state->current_text.size());
            const int sel_start = std::clamp(input_selection_start_byte, 0, text_len);
            const int sel_end = std::clamp(input_selection_end_byte, 0, text_len);
            return std::pair{std::min(sel_start, sel_end), std::max(sel_start, sel_end)};
        };
        const auto copy_selected_text = [&]() {
            if (True(ime_param->option &
                     (OrbisImeOption::DISABLE_COPY_PASTE | OrbisImeOption::PASSWORD))) {
                return;
            }
            const std::string current = state->current_text.to_string();
            const auto [sel_start, sel_end] = get_selection_byte_range();
            if (sel_end > sel_start) {
                const std::string selection =
                    current.substr(static_cast<std::size_t>(sel_start),
                                   static_cast<std::size_t>(sel_end - sel_start));
                ImGui::SetClipboardText(selection.c_str());
            } else {
                ImGui::SetClipboardText(current.c_str());
            }
        };
        const auto collapse_selection_to_caret = [&](int caret_utf16) {
            const int len = text_length_utf16();
            const int clamped_caret = std::clamp(caret_utf16, 0, len);
            text_select_mode = false;
            text_select_anchor_utf16 = clamped_caret;
            text_select_focus_utf16 = clamped_caret;
            apply_selection_state();
            panel_selection = PanelSelectionTarget::Keyboard;
        };
        const auto begin_text_selection_from_caret = [&]() {
            text_select_mode = true;
            const int len = text_length_utf16();
            const int caret = std::clamp(state->caret_index, 0, len);
            text_select_anchor_utf16 = caret;
            text_select_focus_utf16 = caret;
            apply_selection_state();
            panel_selection = PanelSelectionTarget::Keyboard;
        };
        const auto select_all_text = [&]() {
            text_select_mode = true;
            const int len = text_length_utf16();
            text_select_anchor_utf16 = 0;
            text_select_focus_utf16 = len;
            apply_selection_state();
            panel_selection = PanelSelectionTarget::Keyboard;
        };
        const auto open_main_menu = [&]() {
            OpenOskMainEditMenu(edit_menu_popup, edit_menu_index, menu_activate_armed);
        };
        const auto open_actions_menu = [&]() {
            if (True(ime_param->option & OrbisImeOption::DISABLE_COPY_PASTE)) {
                return;
            }
            OpenOskActionsEditMenu(edit_menu_popup, edit_menu_index, menu_activate_armed);
        };
        const auto apply_main_menu_action = [&](int action_index) {
            state->UseInputDevice(OrbisImeDeviceType::Controller);
            switch (action_index) {
            case 0: // Select
                begin_text_selection_from_caret();
                edit_menu_popup = EditMenuPopup::None;
                break;
            case 1: // Select All
                select_all_text();
                open_actions_menu();
                break;
            case 2: // Paste
                if (has_clipboard_text()) {
                    (void)insert_text_at_caret(ImGui::GetClipboardText());
                }
                edit_menu_popup = EditMenuPopup::None;
                break;
            default:
                break;
            }
        };
        const auto apply_actions_menu_action = [&](int action_index) {
            state->UseInputDevice(OrbisImeDeviceType::Controller);
            switch (action_index) {
            case 0: // Copy
                copy_selected_text();
                collapse_selection_to_caret(text_select_focus_utf16 >= 0 ? text_select_focus_utf16
                                                                         : input_cursor_utf16);
                edit_menu_popup = EditMenuPopup::None;
                break;
            case 1: // Paste
                if (has_clipboard_text()) {
                    (void)insert_text_at_caret(ImGui::GetClipboardText());
                }
                edit_menu_popup = EditMenuPopup::None;
                break;
            default:
                break;
            }
        };

        bool opened_menu_this_frame = false;
        OskShortcutRepeatState shortcut_repeat_state{prev_virtual_square_down,
                                                     prev_virtual_l1_down,
                                                     prev_virtual_r1_down,
                                                     l2_shortcut_armed,
                                                     virtual_square_next_repeat_time,
                                                     virtual_l1_next_repeat_time,
                                                     virtual_r1_next_repeat_time,
                                                     virtual_triangle_next_repeat_time};
        const OskShortcutActionResult shortcut_action = EvaluateOskShortcutAction(
            allow_osk_shortcuts, menu_modal,
            kb_state.pressed_action == Libraries::Ime::ImeKbKeyAction::None, panel_input,
            virtual_pad_input, panel_pad_state.prev_virtual_buttons, kb_layout_selection,
            shortcut_repeat_state);
        bool keyboard_action_from_hotkey = false;
        if (shortcut_action.clear_all) {
            (void)clear_all_text();
        } else if (shortcut_action.action != Libraries::Ime::ImeKbKeyAction::None) {
            kb_state.pressed_action = shortcut_action.action;
            keyboard_action_from_hotkey = true;
        }
        const auto osk_key = Libraries::Ime::QueueImeOskKey(
            kb_state.pressed_action, kb_state.pressed_text, kb_layout_selection.variant,
            kb_layout_selection.case_state != Libraries::Ime::ImeKbCaseState::Lower,
            keyboard_action_from_hotkey ? shortcut_action.repeat : kb_state.pressed_repeat,
            keyboard_action_from_hotkey);
        if (kb_state.pressed_action != ImeKbKeyAction::None) {
            state->UseInputDevice(OrbisImeDeviceType::Controller);
        }
        state->keyboard_link = osk_key;
        switch (kb_state.pressed_action) {
        case Libraries::Ime::ImeKbKeyAction::Character:
            consume_temporary_uppercase(insert_composed_text(kb_state.pressed_text));
            break;
        case Libraries::Ime::ImeKbKeyAction::Tab:
            (void)insert_text_at_caret("\t");
            break;
        case Libraries::Ime::ImeKbKeyAction::FullWidth:
            ConfirmComposition();
            kb_layout_selection.full_width = !kb_layout_selection.full_width;
            break;
        case Libraries::Ime::ImeKbKeyAction::JapaneseVoicing:
        case Libraries::Ime::ImeKbKeyAction::JapaneseSmall:
        case Libraries::Ime::ImeKbKeyAction::JapanesePunctuation: {
            if (kb_state.pressed_action == Libraries::Ime::ImeKbKeyAction::JapanesePunctuation) {
                ConfirmComposition();
            }
            if (state->composition.Active()) {
                const auto& reading = state->composition.Reading();
                const int end =
                    Utf16CountFromUtf8Range(reading.data(), reading.data() + reading.size());
                if (const auto edit =
                        GetImeJapaneseKeyEdit(reading.c_str(), end, end, kb_state.pressed_action)) {
                    auto updated = reading;
                    const int first = Utf8ByteIndexFromUtf16Index(reading.c_str(), edit->start);
                    const int last = Utf8ByteIndexFromUtf16Index(reading.c_str(), edit->end);
                    updated.replace(first, last - first, edit->text);
                    if (state->composition.Rewrite(updated)) {
                        UpdateComposition();
                    }
                }
                break;
            }
            const auto [start, end] = selection_utf16_range();
            if (const auto edit = GetImeJapaneseKeyEdit(state->current_text.begin(), start, end,
                                                        kb_state.pressed_action)) {
                (void)apply_text_edit(edit->start, edit->end, edit->text.c_str());
            }
            break;
        }
        case Libraries::Ime::ImeKbKeyAction::Keyboard:
            ConfirmComposition();
            language_picker.Open(kb_layout_selection);
            opened_menu_this_frame = language_picker.IsOpen();
            native_input_active = false;
            request_input_focus = false;
            ImGui::ClearActiveID();
            break;
        case Libraries::Ime::ImeKbKeyAction::Shift:
            CycleKeyboardCaseState(kb_layout_selection);
            break;
        case Libraries::Ime::ImeKbKeyAction::SymbolsMode:
            ConfirmComposition();
            ToggleKeyboardFamilyMode(kb_layout_selection, kb_alpha_family,
                                     ImeKbLayoutFamily::Symbols);
            break;
        case Libraries::Ime::ImeKbKeyAction::AlternateMode:
            ConfirmComposition();
            ToggleKeyboardFamilyMode(kb_layout_selection, kb_alpha_family,
                                     ImeKbLayoutFamily::Alternate);
            if (!keyboard_action_from_hotkey &&
                FocusKeyboardActionKeySelection(kb_layout_selection, ImeKbKeyAction::AlternateMode,
                                                pending_keyboard_row, pending_keyboard_col)) {
                last_keyboard_selected_row = pending_keyboard_row;
                last_keyboard_selected_col = pending_keyboard_col;
                panel_selection = PanelSelectionTarget::Keyboard;
            }
            break;
        case Libraries::Ime::ImeKbKeyAction::ArrowLeft:
            ConfirmComposition();
            RequestCaretMove(OrbisImeCaretMovementDirection::Left, text_select_mode);
            break;
        case Libraries::Ime::ImeKbKeyAction::ArrowRight:
            ConfirmComposition();
            RequestCaretMove(OrbisImeCaretMovementDirection::Right, text_select_mode);
            break;
        case Libraries::Ime::ImeKbKeyAction::ArrowUp:
        case Libraries::Ime::ImeKbKeyAction::ArrowDown: {
            const bool down = kb_state.pressed_action == Libraries::Ime::ImeKbKeyAction::ArrowDown;
            RequestCaretMove(down ? OrbisImeCaretMovementDirection::Down
                                  : OrbisImeCaretMovementDirection::Up,
                             text_select_mode);
            break;
        }
        case Libraries::Ime::ImeKbKeyAction::PageNext:
            CycleKeyboardSymbolPage(kb_layout_selection);
            break;
        case Libraries::Ime::ImeKbKeyAction::Space:
            (void)insert_composed_text(" ");
            break;
        case Libraries::Ime::ImeKbKeyAction::Backspace:
            backspace_composition();
            break;
        case Libraries::Ime::ImeKbKeyAction::NewLine:
            ConfirmComposition();
            if (metrics_cfg.multiline) {
                (void)insert_text_at_caret("\n");
            } else {
                accept_pressed = true;
            }
            break;
        case Libraries::Ime::ImeKbKeyAction::Menu:
            ConfirmComposition();
            if (edit_menu_popup == EditMenuPopup::None) {
                if (text_select_mode) {
                    open_actions_menu();
                } else {
                    open_main_menu();
                }
                opened_menu_this_frame = true;
            } else {
                edit_menu_popup = EditMenuPopup::None;
                menu_activate_armed = true;
            }
            break;
        case Libraries::Ime::ImeKbKeyAction::Gyro:
            if (True(kb_layout_selection.ext_options & OrbisImeExtOption::DISABLE_POINTER)) {
                break;
            }
            if (gyro_pointer.active && !keyboard_action_from_hotkey) {
                gyro_pointer.active = false;
                break;
            }
            if (!gyro_pointer.active) {
                InitializeDefaultOskSelectionAnchor(
                    kb_layout_selection, kb_layout_selection.ext_options, pending_keyboard_row,
                    pending_keyboard_col, last_keyboard_selected_row, last_keyboard_selected_col);
            }
            gyro_pointer = {.active = true};
            pointer_navigation_active = false;
            if (native_input_active) {
                native_input_active = false;
                ImGui::ClearActiveID();
            }
            panel_selection = PanelSelectionTarget::Keyboard;
            break;
        case Libraries::Ime::ImeKbKeyAction::Done:
            accept_pressed = true;
            break;
        default:
            break;
        }
        state->keyboard_link.reset();
        if (kb_state.done_pressed) {
            accept_pressed = true;
        }

        if (text_select_mode && edit_menu_popup == EditMenuPopup::None &&
            !pointer_navigation_active) {
            if (nav_left || nav_right || nav_up || nav_down) {
                RequestCaretMove(nav_left    ? OrbisImeCaretMovementDirection::Left
                                 : nav_right ? OrbisImeCaretMovementDirection::Right
                                 : nav_up    ? OrbisImeCaretMovementDirection::Up
                                             : OrbisImeCaretMovementDirection::Down,
                                 true);
            } else if (panel_activate_pressed) {
                open_actions_menu();
                opened_menu_this_frame = true;
            }
        }

        if (CloseOskEditMenuOnCancel(edit_menu_popup, cancel_pressed, menu_activate_armed)) {
            // Popup closed.
        } else if (text_select_mode && cancel_pressed) {
            cancel_pressed = false;
            text_select_mode = false;
            const int len = text_length_utf16();
            const int caret = std::clamp(text_select_focus_utf16, 0, len);
            text_select_anchor_utf16 = caret;
            text_select_focus_utf16 = caret;
            apply_selection_state();
        }

        if (edit_menu_popup != EditMenuPopup::None) {
            const bool clipboard_ready = has_clipboard_text();
            const auto previous_popup = edit_menu_popup;
            (void)DrawAndHandleOskEditMenuPopup(
                edit_menu_popup, edit_menu_index, metrics, draw, pointer_navigation_active, nav_up,
                nav_down, cross_down, panel_activate_pressed, opened_menu_this_frame,
                menu_activate_armed, clipboard_ready, 1000, "##ImeEditMenuItem", true,
                kb_layout_selection.language,
                [&](const EditMenuPopup source_popup, const int action_index) {
                    if (source_popup == EditMenuPopup::Main) {
                        apply_main_menu_action(action_index);
                    } else {
                        apply_actions_menu_action(action_index);
                    }
                });
            if (edit_menu_popup != EditMenuPopup::None && edit_menu_popup != previous_popup) {
                opened_menu_this_frame = true;
            }
        }

        const bool language_picker_was_open = language_picker.IsOpen();
        if (!hide_keypanel &&
            Libraries::Ime::DrawImeKeyboardLanguagePicker(
                language_picker, kb_layout_selection, metrics, kb_layout, kb_params, nav_left,
                nav_right, cross_down, panel_activate_pressed_raw, cancel_pressed,
                opened_menu_this_frame, pointer_navigation_active)) {
            RememberImeKeyboard(ime_param->user_id, kb_layout_selection);
            if (ime_param->type == OrbisImeType::Default &&
                False(ime_param->option & OrbisImeOption::PASSWORD)) {
                state->composition.Configure(
                    kb_layout_selection.variant, EmulatorSettings.GetImeDictionaryDir(),
                    True(ime_param->option & OrbisImeOption::EXPANDED_PREEDIT_BUFFER),
                    application_dictionary,
                    extended_param && True(extended_param->option &
                                           OrbisImeExtOption::ADDITIONAL_DICTIONARY_PRIORITY_MODE));
            }
            kb_alpha_family = kb_layout_selection.family == ImeKbLayoutFamily::Alternate
                                  ? ImeKbLayoutFamily::Alternate
                                  : ImeKbLayoutFamily::Alphabet;
        }
        if (language_picker_was_open && !language_picker.IsOpen()) {
            accept_armed = false;
        }

        Dummy({metrics.kb_size.x, metrics.kb_size.y + metrics.padding_bottom});

        if (state->composition.Active() &&
            !(native_input_active && extended_param &&
              True(extended_param->option & OrbisImeExtOption::DISABLE_LIST_FOR_EXT_KEYBOARD))) {
            const int chosen = DrawImeCandidates(
                state->composition, metrics.predict_pos, metrics.predict_size,
                (pointer_navigation_active || gyro_input) && !menu_modal,
                aiming_above_keys ? kb_params.gyro_pointer : std::nullopt,
                allow_osk_shortcuts && accept_armed && panel_activate_pressed_raw, style_config);
            if (chosen >= 0) {
                state->UseInputDevice(OrbisImeDeviceType::Controller);
                ConfirmComposition(chosen);
            }
            if (pointer_navigation_active &&
                IsMouseHoveringRect(metrics.predict_pos,
                                    {metrics.predict_pos.x + metrics.predict_size.x,
                                     metrics.predict_pos.y + metrics.predict_size.y}) &&
                io.MouseWheel != 0) {
                if (state->composition.Cycle(io.MouseWheel < 0 ? 1 : -1)) {
                    state->UseInputDevice(OrbisImeDeviceType::Controller);
                    UpdateComposition();
                }
            }
        }
        if (kb_params.gyro_pointer && gyro_pointer.active) {
            DrawImeGyroReticle(*kb_params.gyro_pointer, kb_layout.key_h, kb_params.key_text);
        }
        const bool osk_accept =
            accept_pressed && (kb_state.pressed_action == ImeKbKeyAction::Done ||
                               kb_state.pressed_action == ImeKbKeyAction::NewLine);
        auto accept_key = osk_accept ? osk_key : ImeKeyboardLink{};
        const bool keyboard_accept = native_accept_pressed && !accept_pressed;
        const auto accept_device =
            keyboard_accept ? OrbisImeDeviceType::ExtKeyboard : OrbisImeDeviceType::Controller;
        const auto cancel_device = cancel_composition_key ? OrbisImeDeviceType::ExtKeyboard
                                                          : OrbisImeDeviceType::Controller;
        if (keyboard_accept) {
            const auto key =
                IsKeyPressed(ImGuiKey_Enter, false) ? ImGuiKey_Enter : ImGuiKey_KeypadEnter;
            accept_key = FindKeyboardLink(key);
        }
        cancel_pressed |= cancel_composition_key;
        accept_pressed |= std::exchange(native_accept_pressed, false);
        if (state->composition.Active() && accept_pressed) {
            auto input = state->BindKeyboardLink(accept_key, accept_device);
            ConfirmComposition();
            accept_pressed = false;
        }
        if (state->composition.Active() && cancel_pressed) {
            auto input = state->BindKeyboardLink(
                cancel_composition_key ? FindKeyboardLink(ImGuiKey_Escape) : ImeKeyboardLink{},
                cancel_device);
            CancelComposition();
            cancel_pressed = false;
        }
        if (accept_pressed || cancel_pressed) {
            ConsumeOskFinishButtonsForGuest(
                virtual_pad, !accept_pressed && cancel_shortcut_pressed,
                accept_pressed && shortcut_action.action == Libraries::Ime::ImeKbKeyAction::Done);
        }
        if (accept_pressed) {
            auto input = state->BindKeyboardLink(accept_key, accept_device);
            state->SendFinishEvent(OrbisImeEventId::PressEnter);
        } else if (cancel_pressed) {
            state->UseInputDevice(cancel_device);
            state->SendFinishEvent(OrbisImeEventId::PressClose);
        }

        CommitOskPadInputFrame(panel_input, panel_pad_state);
        Libraries::Ime::LockImeWindowScroll();
        if (input_context && native_input_active) {
            const u32 method_state = (input_context->mode & 0x1c000000U) |
                                     (state->composition.Active() ? 0x01000000U : 0U) |
                                     (state->composition.Selected() >= 0 ? 0x02000000U : 0U);
            if (input_method_state != method_state) {
                auto input =
                    state->BindKeyboardLink(method_key, method_key ? OrbisImeDeviceType::ExtKeyboard
                                                                   : OrbisImeDeviceType::None);
                input_method_state = method_state;
                OrbisImeEvent event{};
                event.id = OrbisImeEventId::ChangeInputMethodState;
                event.param.input_method_state = method_state;
                state->SendEvent(&event, false);
            }
        }
        Libraries::Ime::SetImeKeyboardCompositionState(state->composition.Active(),
                                                       state->composition.Selected() >= 0);
        Libraries::Ime::DrawImePanelBorder();
        SetWindowFontScale(1.0f);
    }
    End();

    first_render = false;
}

ImeKeyboardLink ImeUi::FindKeyboardLink(ImGuiKey key) const {
    const auto found = std::ranges::find(keyboard_keys, key, &ImeKeyboardKey::key);
    return found == keyboard_keys.end() ? ImeKeyboardLink{} : found->link;
}

bool ImeUi::DrawInputText(const ImePanelMetrics& metrics, bool pointer_selection_enabled) {
    const bool multiline = True(ime_param->option & OrbisImeOption::MULTILINE);
    if (auto* input = GetInputTextState(GetID("##ImeInput"));
        input && input->TextA.Data &&
        std::strcmp(input->TextA.Data, state->current_text.begin()) != 0) {
        input->ReloadUserBufAndKeepSelection();
        input->ReloadSelectionStart = state->caret_byte_index;
        input->ReloadSelectionEnd = state->caret_byte_index;
        last_input_text.clear();
        last_input_caret = -1;
    }
    const ImVec2 input_size = metrics.input_size;
    const ImVec2 rect_min = metrics.input_pos_screen;
    const ImVec2 rect_max{rect_min.x + input_size.x, rect_min.y + input_size.y};
    const bool clicked_input = direct_input_enabled && pointer_selection_enabled &&
                               IsMouseClicked(ImGuiMouseButton_Left, false) &&
                               IsMouseHoveringRect(rect_min, rect_max, false);
    if (clicked_input) {
        native_input_active = true;
        text_select_mode = false;
        request_input_focus = false;
        request_input_select_all = false;
        pending_input_selection_apply = false;
        state->caret_dirty = false;
    }
    if (request_input_focus) {
        SetKeyboardFocusHere();
        request_input_focus = false;
    }

    if (state->caret_dirty) {
        const char* text = state->current_text.begin();
        const int len_utf16 =
            Utf16CountFromUtf8Range(text, text + static_cast<int>(state->current_text.size()));
        int caret_utf16 = state->caret_index;
        if (caret_utf16 < 0) {
            caret_utf16 = 0;
        } else if (caret_utf16 > len_utf16) {
            caret_utf16 = len_utf16;
        }
        const int caret_byte = Utf8ByteIndexFromUtf16Index(text, caret_utf16);
        state->caret_index = caret_utf16;
        state->caret_byte_index = caret_byte;
        input_cursor_utf16 = caret_utf16;
        input_cursor_byte = caret_byte;
        const int start = state->selection_length ? state->selection_index : caret_utf16;
        input_selection_start_byte = Utf8ByteIndexFromUtf16Index(text, start);
        input_selection_end_byte =
            Utf8ByteIndexFromUtf16Index(text, start + state->selection_length);
        if (!text_select_mode) {
            text_select_anchor_utf16 = caret_utf16;
        }
        text_select_focus_utf16 = caret_utf16;
        if (native_input_active) {
            pending_input_selection_apply = true;
            request_input_focus = GetActiveID() != GetID("##ImeInput");
        } else {
            pending_input_selection_apply = false;
            request_input_focus = false;
            state->caret_dirty = false;
        }
    }

    if (!direct_input_enabled) {
        if (GetActiveID() == GetID("##ImeInput")) {
            ClearActiveID();
        }
        return false;
    }
    SetCursorPos(metrics.input_pos_local);
    ImGuiKey edit_key = ImGuiKey_None;
    if (native_input_active && GetActiveID() == GetID("##ImeInput")) {
        if (!extended_param ||
            False(extended_param->disable_device & OrbisImeDisableDevice::EXT_KEYBOARD)) {
            constexpr std::array keys{ImGuiKey_LeftArrow, ImGuiKey_RightArrow, ImGuiKey_UpArrow,
                                      ImGuiKey_DownArrow};
            constexpr std::array directions{
                OrbisImeCaretMovementDirection::Left, OrbisImeCaretMovementDirection::Right,
                OrbisImeCaretMovementDirection::Up, OrbisImeCaretMovementDirection::Down};
            for (size_t i = 0; i < keys.size(); ++i) {
                const auto owner = GetID("##ImeInput");
                SetKeyOwner(keys[i], owner, ImGuiInputFlags_LockThisFrame);
                if (IsKeyPressed(keys[i], ImGuiInputFlags_Repeat, owner)) {
                    auto input = state->BindKeyboardLink(FindKeyboardLink(keys[i]));
                    RequestCaretMove(directions[i], GetIO().KeyShift);
                }
            }
        }
        if (IsKeyPressed(ImGuiKey_Enter, false) || IsKeyPressed(ImGuiKey_KeypadEnter, false)) {
            if (multiline && GetIO().KeyAlt) {
                native_newline_pressed = true;
                edit_key =
                    IsKeyPressed(ImGuiKey_Enter, false) ? ImGuiKey_Enter : ImGuiKey_KeypadEnter;
            } else {
                native_accept_pressed = true;
            }
        }
        if (edit_key == ImGuiKey_None && !IsMouseClicked(ImGuiMouseButton_Left, false)) {
            constexpr std::array keys{ImGuiKey_PageUp, ImGuiKey_PageDown, ImGuiKey_Home,
                                      ImGuiKey_End,    ImGuiKey_Delete,   ImGuiKey_Backspace,
                                      ImGuiKey_Tab};
            const auto key =
                std::ranges::find_if(keys, [](ImGuiKey key) { return IsKeyPressed(key); });
            if (key != keys.end()) {
                edit_key = *key;
            } else if (GetIO().ConfigMacOSXBehaviors ? GetIO().KeySuper : GetIO().KeyCtrl) {
                constexpr std::array shortcuts{ImGuiKey_A, ImGuiKey_X, ImGuiKey_V, ImGuiKey_Z,
                                               ImGuiKey_Y};
                const auto shortcut =
                    std::ranges::find_if(shortcuts, [](ImGuiKey key) { return IsKeyPressed(key); });
                if (shortcut != shortcuts.end()) {
                    edit_key = *shortcut;
                }
            }
        }
    }

    ImGuiInputTextFlags flags =
        ImGuiInputTextFlags_CallbackAlways | ImGuiInputTextFlags_CallbackCharFilter;
    if ((static_cast<u32>(ime_param->option) & InternalOption::EnableTab) != 0) {
        flags |= ImGuiInputTextFlags_AllowTabInput;
    }
    if (multiline) {
        flags |= ImGuiInputTextFlags_Multiline;
    }
    if (!native_input_active || (extended_param && True(extended_param->disable_device &
                                                        OrbisImeDisableDevice::EXT_KEYBOARD))) {
        flags |= ImGuiInputTextFlags_ReadOnly;
    }

    PushStyleColor(ImGuiCol_FrameBg, ImeColorToImVec4(style_config.color_text_field));
    PushStyleColor(ImGuiCol_FrameBgHovered, ImeColorToImVec4(style_config.color_preedit));
    PushStyleColor(ImGuiCol_FrameBgActive, ImeColorToImVec4(style_config.color_preedit));
    PushStyleColor(ImGuiCol_Text, ImeColorToImVec4(style_config.color_text));
    PushItemFlag(ImGuiItemFlags_NoNav, !native_input_active);
    PushItemFlag(ImGuiItemFlags_Disabled, language_picker.IsVisible());
    auto input = state->BindKeyboardLink(
        FindKeyboardLink(edit_key),
        edit_key == ImGuiKey_None ? OrbisImeDeviceType::None : OrbisImeDeviceType::ExtKeyboard);
    Libraries::Ime::DrawImeInputText("##ImeInput", nullptr, state->current_text.begin(),
                                     state->current_text.capacity(), input_size, flags,
                                     InputTextCallback, this,
                                     True(ime_param->option & OrbisImeOption::PASSWORD),
                                     True(ime_param->option & OrbisImeOption::DISABLE_COPY_PASTE));
    PopItemFlag();
    PopItemFlag();

    const ImRect frame_rect = {GetItemRectMin(), GetItemRectMax()};
    if (!IsItemActive()) {
        DrawInactiveCaretOverlay(GetID("##ImeInput"), frame_rect, state->current_text.begin(),
                                 input_cursor_byte, input_selection_start_byte,
                                 input_selection_end_byte, multiline,
                                 True(ime_param->option & OrbisImeOption::PASSWORD));
    }
    PopStyleColor(4);

    const bool hovered = IsItemHovered();
    if (IsMouseClicked(ImGuiMouseButton_Left, false) && !hovered && native_input_active) {
        native_input_active = false;
    }
    return pointer_selection_enabled && (hovered || IsItemActive() || clicked_input);
}

int ImeUi::InputTextCallback(ImGuiInputTextCallbackData* data) {
    ImeUi* ui = static_cast<ImeUi*>(data->UserData);
    ASSERT(ui);

    if (data->EventFlag == ImGuiInputTextFlags_CallbackAlways &&
        std::exchange(ui->native_newline_pressed, false)) {
        Libraries::Ime::InsertImeInputNewline(data, static_cast<int>(ui->state->max_text_length));
    }

    if (data->EventFlag == ImGuiInputTextFlags_CallbackCharFilter &&
        (data->EventChar == '\n' || data->EventChar == '\r') && ui->native_accept_pressed) {
        return 1;
    }

    if (ui->state->composition.Active()) {
        if (data->EventFlag == ImGuiInputTextFlags_CallbackAlways) {
            const auto* preview = ui->state->current_text.begin();
            if (std::strcmp(data->Buf, preview) != 0) {
                data->DeleteChars(0, data->BufTextLen);
                data->InsertChars(0, preview);
            }
            data->CursorPos = data->SelectionStart = data->SelectionEnd =
                ui->state->caret_byte_index;
        }
        return data->EventFlag == ImGuiInputTextFlags_CallbackCharFilter ? 1 : 0;
    }

    if (data->EventFlag == ImGuiInputTextFlags_CallbackCharFilter) {
        if (!ui->state) {
            return 1;
        }
        const int max_utf16 = static_cast<int>(ui->state->max_text_length);
        if (RejectInputCharByUtf16Limit(data, max_utf16)) {
            return 1;
        }
        if (data->EventChar == '\t' &&
            (static_cast<u32>(ui->ime_param->option) & InternalOption::EnableTab) != 0) {
            return 0;
        }
        if (data->EventChar == '\n' || data->EventChar == '\r') {
            return True(ui->ime_param->option & OrbisImeOption::MULTILINE) &&
                           ui->ime_param->type != OrbisImeType::Number
                       ? 0
                       : 1;
        }
        return IsImeCharacterAllowed(data->EventChar, ui->ime_param->type,
                                     ui->state->input_languages)
                   ? 0
                   : 1;
    }

    auto& last_text = ui->last_input_text;
    auto& lastCaretPos = ui->last_input_caret;
    int buf_len = std::max(0, data->BufTextLen);
    if (!ui->native_input_active) {
        ui->request_input_select_all = false;
        ui->pending_input_selection_apply = false;
        last_text.clear();
        lastCaretPos = -1;
        const int cursor_byte = std::clamp(ui->input_cursor_byte, 0, buf_len);
        const int selection_start = std::clamp(ui->input_selection_start_byte, 0, buf_len);
        const int selection_end = std::clamp(ui->input_selection_end_byte, 0, buf_len);
        data->CursorPos = cursor_byte;
        data->SelectionStart = selection_start;
        data->SelectionEnd = selection_end;
        return 0;
    }

    if (ui->request_input_select_all) {
        data->SelectAll();
        ui->request_input_select_all = false;
    }

    bool caret_set_from_api = ui->state->caret_dirty;
    if (ui->pending_input_selection_apply) {
        const int len_chars = Utf16CountFromUtf8Range(data->Buf, data->Buf + buf_len);
        int anchor = ui->text_select_anchor_utf16;
        int focus = ui->text_select_focus_utf16;
        if (anchor < 0 || focus < 0) {
            const int caret_utf16 = Utf16CountFromUtf8Range(data->Buf, data->Buf + data->CursorPos);
            anchor = caret_utf16;
            focus = caret_utf16;
        }
        anchor = std::clamp(anchor, 0, len_chars);
        focus = std::clamp(focus, 0, len_chars);
        const int anchor_byte = Utf8ByteIndexFromUtf16Index(data->Buf, anchor);
        const int focus_byte = Utf8ByteIndexFromUtf16Index(data->Buf, focus);
        data->CursorPos = focus_byte;
        data->SelectionStart = std::min(anchor_byte, focus_byte);
        data->SelectionEnd = std::max(anchor_byte, focus_byte);
        ui->text_select_anchor_utf16 = anchor;
        ui->text_select_focus_utf16 = focus;
        ui->pending_input_selection_apply = false;
        ui->state->caret_dirty = false;
    }

    if (ui->state->caret_dirty && !ui->text_select_mode) {
        const int len_chars = Utf16CountFromUtf8Range(data->Buf, data->Buf + buf_len);
        int caret = ui->state->caret_index;
        if (caret < 0) {
            caret = 0;
        } else if (caret > len_chars) {
            caret = len_chars;
        }
        const int caret_byte = Utf8ByteIndexFromUtf16Index(data->Buf, caret);
        data->CursorPos = caret_byte;
        data->SelectionStart = caret_byte;
        data->SelectionEnd = caret_byte;
        ui->state->caret_index = caret;
        ui->state->caret_byte_index = caret_byte;
        ui->state->caret_dirty = false;
        caret_set_from_api = true;
    }

    if (ClampInputBufferToUtf16Limit(data, static_cast<int>(ui->state->max_text_length))) {
        buf_len = std::max(0, data->BufTextLen);
    }

    const int cursor_byte = std::clamp(data->CursorPos, 0, buf_len);

    constexpr std::size_t kImeTextCapacity = ORBIS_IME_MAX_TEXT_LENGTH + 1;
    const std::size_t max_orbis_len = std::min<std::size_t>(
        static_cast<std::size_t>(ui->state->max_text_length) + 1, kImeTextCapacity);

    if (lastCaretPos < 0) {
        std::array<char16_t, kImeTextCapacity> snapshot{};
        Libraries::Ime::ConvertUTF8ToOrbis(ui->state->current_text.begin(),
                                           ui->state->current_text.size(), snapshot.data(),
                                           max_orbis_len);
        last_text.assign(snapshot.data());
        lastCaretPos = ui->state->caret_byte_index;
    }

    std::array<char16_t, kImeTextCapacity> current_text_u16{};
    Libraries::Ime::ConvertUTF8ToOrbis(data->Buf, data->BufTextLen, current_text_u16.data(),
                                       max_orbis_len);
    std::u16string current_text(current_text_u16.data());

    const int selection_start =
        std::clamp(std::min(data->SelectionStart, data->SelectionEnd), 0, buf_len);
    const int selection_end =
        std::clamp(std::max(data->SelectionStart, data->SelectionEnd), 0, buf_len);
    const u32 selection_index = Utf16CountFromUtf8Range(data->Buf, data->Buf + selection_start);
    const u32 selection_length =
        Utf16CountFromUtf8Range(data->Buf + selection_start, data->Buf + selection_end);
    const bool selection_changed = ui->state->selection_index != selection_index ||
                                   ui->state->selection_length != selection_length;
    ui->state->selection_index = selection_index;
    ui->state->selection_length = selection_length;
    const bool text_changed = current_text != last_text;
    if (text_changed) {
        ui->text_select_mode = false;
        ui->state->UseInputDevice(OrbisImeDeviceType::ExtKeyboard);
    }
    const bool caret_moved = cursor_byte != lastCaretPos && !caret_set_from_api;
    const auto caret =
        static_cast<u32>(Utf16CountFromUtf8Range(data->Buf, data->Buf + cursor_byte));
    if (text_changed) {
        const auto first = std::mismatch(last_text.begin(), last_text.end(), current_text.begin(),
                                         current_text.end())
                               .first;
        const auto prefix = static_cast<u32>(first - last_text.begin());
        std::size_t old_tail = last_text.size();
        std::size_t new_tail = current_text.size();
        while (old_tail > prefix && new_tail > prefix &&
               last_text[old_tail - 1] == current_text[new_tail - 1]) {
            --old_tail;
            --new_tail;
        }
        const s32 removed = static_cast<s32>(old_tail - prefix);
        const s32 inserted = static_cast<s32>(new_tail - prefix);
        if (removed != 0 && inserted != 0) {
            last_text.erase(prefix, removed);
            ui->state->selection_length = 0;
            ui->state->SendTextEvent(prefix, prefix, -removed, std::move(last_text));
            ui->state->selection_length = selection_length;
        }
        ui->state->SendTextEvent(caret, prefix, inserted != 0 ? inserted : -removed, current_text);
        last_text = std::move(current_text);
    } else if (caret_moved || selection_changed) {
        OrbisImeEvent event{};
        event.id = OrbisImeEventId::UpdateText;
        event.param.text.caret_index = caret;
        event.param.text.area_num = 1;
        event.param.text.text_area[0].mode = OrbisImeTextAreaMode::Edit;
        ui->state->SendEvent(&event);
    }
    lastCaretPos = cursor_byte;

    const int selection_start_byte =
        std::clamp(std::min(data->SelectionStart, data->SelectionEnd), 0, buf_len);
    const int selection_end_byte =
        std::clamp(std::max(data->SelectionStart, data->SelectionEnd), 0, buf_len);
    ui->input_cursor_byte = cursor_byte;
    ui->input_cursor_utf16 = Utf16CountFromUtf8Range(data->Buf, data->Buf + cursor_byte);
    ui->input_selection_start_byte = selection_start_byte;
    ui->input_selection_end_byte = selection_end_byte;
    ui->state->caret_byte_index = cursor_byte;
    ui->state->caret_index = ui->input_cursor_utf16;
    ui->state->caret_dirty = false;

    if (!ui->text_select_mode) {
        ui->text_select_anchor_utf16 = ui->input_cursor_utf16;
        ui->text_select_focus_utf16 = ui->input_cursor_utf16;
    }

    return 0;
}

void ImeUi::Close() {
    std::scoped_lock lock(draw_mutex);
    if (!state) {
        return;
    }
    state = nullptr;
    RemoveLayer(this);
    if (gamepad_input_capture_active) {
        ImGui::Core::ReleaseGamepadInputCapture();
        gamepad_input_capture_active = false;
    }
}

}; // namespace Libraries::Ime
