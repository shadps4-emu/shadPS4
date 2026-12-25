// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "core/libraries/ime/ime_composition.h"
#include "core/libraries/ime/ime_japanese_charset.h"
#include "core/libraries/ime/ime_ui_shared.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>
#include <numbers>
#include <string>
#include <SDL3/SDL_keyboard.h>
#include <SDL3/SDL_stdinc.h>
#include <magic_enum/magic_enum_flags.hpp>

#include "common/scope_exit.h"
#include "common/singleton.h"
#include "core/emulator_settings.h"
#include "core/file_sys/fs.h"
#include "core/kernel/kernel.h"
#include "core/libraries/ime/ime.h"
#include "core/libraries/ime/ime_kb_language.h"
#include "imgui/notifications_layer.h"
#include "input/controller.h"

namespace Libraries::Ime {

std::shared_ptr<const ImeDictionary> LoadImeApplicationDictionary(
    const OrbisImeParamExtended* extended) {
    if (!extended || False(extended->option & OrbisImeExtOption::ENABLE_ADDITIONAL_DICTIONARY) ||
        !extended->additional_dictionary_path) {
        return {};
    }
    auto* memory = ::Core::Memory::Instance();
    std::string path;
    for (std::size_t i = 0; i < 1024; ++i) {
        const auto* character = extended->additional_dictionary_path + i;
        if (!memory->IsValidMapping(reinterpret_cast<VAddr>(character), 1)) {
            return {};
        }
        if (*character == 0) {
            auto* mounts = Common::Singleton<::Core::FileSys::MntPoints>::Instance();
            return !path.empty() && mounts->GetMount(path)
                       ? ImeDictionary::LoadApplication(mounts->GetHostPath(path))
                       : nullptr;
        }
        if (static_cast<unsigned char>(*character) > 0x7f) {
            return {};
        }
        path += *character;
    }
    return {};
}

bool IsImeKeyPanelHidden(OrbisImeOption option, OrbisImeExtOption extended,
                         OrbisImeDisableDevice disabled) {
    const bool accessibility = True(extended & OrbisImeExtOption::ENABLE_ACCESSIBILITY) &&
                               (True(extended & OrbisImeExtOption::ACCESSIBILITY_PANEL_FORCED) ||
                                EmulatorSettings.IsImeAccessibilityEnabled());
    return !accessibility && True(option & OrbisImeOption::EXT_KEYBOARD) &&
           True(extended & OrbisImeExtOption::HIDE_KEYPANEL_IF_EXT_KEYBOARD) &&
           False(disabled & OrbisImeDisableDevice::EXT_KEYBOARD) && SDL_HasKeyboard();
}

ImeKbGridLayout BuildImeKeyboardGridLayout(const ImePanelMetrics& metrics,
                                           const ImeKbLayoutModel& model, float key_gap_y) {
    ImeKbGridLayout kb_layout{};
    kb_layout.pos = metrics.kb_pos;
    kb_layout.size = metrics.kb_size;
    kb_layout.key_gap_x = metrics.key_gap;
    kb_layout.key_gap_y = key_gap_y;
    kb_layout.cols = std::max(1, static_cast<int>(model.cols));
    kb_layout.rows = std::max(1, static_cast<int>(model.rows));
    const int layout_rows = std::max(1, kb_layout.rows);
    kb_layout.fixed_bottom_rows = ImeSelectionGridIndex::ResolveFunctionRows(
        layout_rows, static_cast<int>(model.function_rows));
    if (kb_layout.fixed_bottom_rows > 0) {
        kb_layout.bottom_row_h = std::max(8.0f, metrics.key_h);
        const int typing_rows = std::max(1, layout_rows - kb_layout.fixed_bottom_rows);
        const float typing_area_h =
            kb_layout.size.y - kb_layout.key_gap_y * static_cast<float>(layout_rows - 1) -
            kb_layout.bottom_row_h * static_cast<float>(kb_layout.fixed_bottom_rows);
        const float computed_typing_key_h = typing_area_h / static_cast<float>(typing_rows);
        kb_layout.key_h = std::max(8.0f, computed_typing_key_h);
    } else {
        kb_layout.fixed_bottom_rows = 0;
        kb_layout.bottom_row_h = 0.0f;
        const float computed_key_h =
            (kb_layout.size.y - kb_layout.key_gap_y * static_cast<float>(layout_rows - 1)) /
            static_cast<float>(layout_rows);
        kb_layout.key_h = std::max(8.0f, computed_key_h);
    }
    kb_layout.corner_radius = metrics.corner_radius;
    return kb_layout;
}

ImeTopPanelNavigation::ImeTopPanelNavigation(const ImeTopPanelLayoutConfig& config)
    : column_elements(std::max(1, static_cast<int>(config.cols)), -1) {
    const int max_col = ColumnCount() - 1;
    const auto append_element = [&](PanelSelectionTarget target, int first, int last) {
        const int index = static_cast<int>(elements.size());
        elements.push_back({target, first, last});
        std::fill(column_elements.begin() + first, column_elements.begin() + last + 1, index);
    };

    elements.reserve(std::min(config.element_count, column_elements.size()));
    for (std::size_t i = 0; i < config.element_count && elements.size() < column_elements.size();
         ++i) {
        const auto& spec = config.elements[i];
        if (spec.id != ImeTopPanelElementId::Prediction && spec.id != ImeTopPanelElementId::Close) {
            continue;
        }
        const auto target = spec.id == ImeTopPanelElementId::Prediction
                                ? PanelSelectionTarget::Prediction
                                : PanelSelectionTarget::Close;
        const int first = std::clamp(static_cast<int>(spec.col), 0, max_col);
        const int last =
            std::min(first + std::max(1, static_cast<int>(spec.col_span)) - 1, max_col);
        append_element(target, first, last);
    }
    if (elements.empty()) {
        append_element(PanelSelectionTarget::Prediction, 0, max_col);
    }
}

int ImeTopPanelNavigation::ColumnCount() const {
    return static_cast<int>(column_elements.size());
}

static int MapImePanelColumn(int col, int source_cols, int destination_cols) {
    if (source_cols <= 1 || destination_cols <= 1) {
        return 0;
    }
    return std::clamp(col, 0, source_cols - 1) * (destination_cols - 1) / (source_cols - 1);
}

int ImeTopPanelNavigation::KeyboardToTopColumn(int col, int keyboard_cols) const {
    return MapImePanelColumn(col, keyboard_cols, ColumnCount());
}

int ImeTopPanelNavigation::TopToKeyboardColumn(int col, int keyboard_cols) const {
    return MapImePanelColumn(col, ColumnCount(), keyboard_cols);
}

int ImeTopPanelNavigation::ElementIndexForColumn(int col) const {
    return col >= 0 && col < ColumnCount() ? column_elements[col] : -1;
}

int ImeTopPanelNavigation::ElementIndexForTarget(PanelSelectionTarget target) const {
    const auto it = std::ranges::find(elements, target, &Element::target);
    return it != elements.end() ? static_cast<int>(it - elements.begin()) : -1;
}

const ImeTopPanelNavigation::Element& ImeTopPanelNavigation::GetElement(int index) const {
    return elements[index];
}

int ImeTopPanelNavigation::ClampColumn(PanelSelectionTarget target, int col) const {
    const int index = ElementIndexForTarget(target);
    if (index < 0) {
        return std::clamp(col, 0, ColumnCount() - 1);
    }
    const auto& element = GetElement(index);
    return std::clamp(col, element.min_col, element.max_col);
}

std::optional<int> FindImeTopPanelNavigationColumn(const ImeTopPanelNavigation& navigation, int col,
                                                   int origin, int direction, bool repeat,
                                                   ImeEdgeWrapNavState& wrap_state, double now) {
    const int span = navigation.ColumnCount();
    for (int step = 1; step <= span; ++step) {
        const int next_col_raw = col + direction * step;
        const int next_col = (next_col_raw + span) % span;
        const int next_element = navigation.ElementIndexForColumn(next_col);
        if (next_element < 0 || next_element == origin) {
            continue;
        }
        const bool crossed_wrap = next_col_raw < 0 || next_col_raw >= span;
        if (ShouldDelayImeEdgeWrap(wrap_state, 0, direction, repeat, crossed_wrap, now,
                                   kPanelEdgeWrapHoldDelaySec)) {
            return std::nullopt;
        }
        return next_col;
    }
    return std::nullopt;
}

void LockImeWindowScroll() {
    ImGui::SetScrollX(0.0f);
    ImGui::SetScrollY(0.0f);
    auto* window = ImGui::GetCurrentWindow();
    window->Scroll = ImVec2(0.0f, 0.0f);
    const float max_f = std::numeric_limits<float>::max();
    window->ScrollTarget = ImVec2(max_f, max_f);
}

void DrawImePanelSelector(SelectorFadeState& state, ImVec2 position, ImVec2 size,
                          float corner_radius, bool selected, bool pulse_triggered,
                          ImDrawFlags corners) {
    constexpr float border_thickness = 2.0f;
    constexpr float inset = 2.0f;
    const double now = ImGui::GetTime();
    if (selected && pulse_triggered) {
        TriggerSelectorPressPulse(state, now);
    }
    UpdateSelectorFadeState(state, position, size, inset, std::max(0.0f, corner_radius - inset),
                            selected, now);
    const float expand =
        selected ? ComputePressPulseExpand(state.press_pulse_started_at, now,
                                           kSelectorPressPulseDurationSec,
                                           border_thickness * kSelectorPressPulseExpandBorderFactor)
                 : 0.0f;
    DrawSelectorFadeState(state, ImGui::GetWindowDrawList(), IM_COL32(255, 255, 255, 18),
                          IM_COL32(248, 248, 248, 255), border_thickness,
                          kSelectorFadeOutDurationSec, now, expand, corners);
}

void DrawImePanelBorder() {
    const auto position = ImGui::GetWindowPos();
    const auto size = ImGui::GetWindowSize();
    auto* draw = ImGui::GetWindowDrawList();
    constexpr float thickness = 1.5f;
    constexpr ImVec2 inset{thickness * 0.5f, thickness * 0.5f};
    draw->PushClipRect(position, position + size, false);
    draw->AddRect(position + inset, position + size - inset, IM_COL32(160, 160, 160, 210),
                  ImGui::GetStyle().WindowRounding, 0, thickness);
    draw->PopClipRect();
}

void DrawImeTopPanelBackground(ImVec2 position, ImVec2 size, ImU32 color, ImDrawFlags corners) {
    const auto window_pos = ImGui::GetWindowPos();
    const auto window_max = window_pos + ImGui::GetWindowSize();
    constexpr float inset = 1.5f;
    const ImVec2 minimum{std::max(position.x, window_pos.x + inset), position.y};
    const ImVec2 maximum{std::min(position.x + size.x, window_max.x - inset), position.y + size.y};
    auto* draw = ImGui::GetWindowDrawList();
    draw->PushClipRect(window_pos, window_max, false);
    draw->AddRectFilled(minimum, maximum, color,
                        std::max(0.0f, ImGui::GetStyle().WindowRounding - inset), corners);
    draw->PopClipRect();
}

bool DrawImeCloseButton(const char* label, const ImePanelMetrics& metrics,
                        const ImeStyleConfig& style, bool native_input_active) {
    ImGui::SetCursorScreenPos(metrics.close_pos);
    ImGui::PushItemFlag(ImGuiItemFlags_NoNav, !native_input_active);
    ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, 0.0f);
    for (const auto color : {ImGuiCol_Button, ImGuiCol_ButtonHovered, ImGuiCol_ButtonActive}) {
        ImGui::PushStyleColor(color, ImVec4{});
    }
    const bool pressed = ImGui::Button(label, metrics.close_size);
    ImGui::PopStyleColor(3);
    ImGui::PopStyleVar();
    ImGui::PopItemFlag();
    const float brightness = ImGui::IsItemActive() ? 0.16f : ImGui::IsItemHovered() ? 0.08f : 0.0f;
    auto* draw = ImGui::GetWindowDrawList();
    DrawImeTopPanelBackground(
        metrics.close_pos, metrics.close_size,
        ImGui::GetColorU32(BrightenColor(ImeColorToImU32(style.color_button_function), brightness)),
        ImDrawFlags_RoundCornersRight);
    const ImVec2 center = metrics.close_pos + metrics.close_size * 0.5f;
    const float extent = metrics.close_size.y * 0.15f;
    const float thickness = std::max(1.0f, metrics.close_size.y * 0.04f);
    const auto color = ImeColorToImU32(style.color_text);
    const ImVec2 diagonal{extent, extent};
    const ImVec2 opposite{extent, -extent};
    draw->AddLine(center - diagonal, center + diagonal, color, thickness);
    draw->AddLine(center - opposite, center + opposite, color, thickness);
    for (const auto endpoint :
         {center - diagonal, center + diagonal, center - opposite, center + opposite}) {
        draw->AddCircleFilled(endpoint, thickness * 0.5f, color);
    }
    return pressed;
}

int DrawImeCandidates(const ImeComposition& composition, ImVec2 position, ImVec2 size,
                      bool pointer_enabled, std::optional<ImVec2> aim, bool aim_pressed,
                      const ImeStyleConfig& style) {
    const auto& candidates = composition.Candidates();
    if (candidates.empty()) {
        return -1;
    }
    auto* draw = ImGui::GetWindowDrawList();
    draw->PushClipRect(position, {position.x + size.x, position.y + size.y}, true);
    const int selected = composition.Selected();
    constexpr int visible = 5;
    const int page = std::max(0, selected) / visible;
    const float cell = size.x / visible;
    const bool mouse_clicked = pointer_enabled && ImGui::IsMouseClicked(ImGuiMouseButton_Left);
    const float text_y = position.y + (size.y - ImGui::GetFontSize()) * 0.5f;
    const ImU32 text_color = ImeColorToImU32(style.color_text);
    const ImU32 highlight_color = ImeColorToImU32(style.color_special);
    int chosen = -1;
    for (int i = page * visible;
         i < std::min(static_cast<int>(candidates.size()), (page + 1) * visible); ++i) {
        const ImVec2 minimum{position.x + (i % visible) * cell, position.y};
        const ImVec2 maximum{minimum.x + cell, minimum.y + size.y};
        const bool aimed = aim && ImRect(minimum, maximum).Contains(*aim);
        if (aimed || (!aim && i == selected)) {
            draw->AddRectFilled(minimum, maximum, highlight_color);
        }
        const auto label = std::to_string(i + 1) + " " + candidates[i];
        draw->PushClipRect(minimum, maximum, true);
        draw->AddText({minimum.x + 4, text_y}, text_color, label.c_str());
        draw->PopClipRect();
        if ((aimed && aim_pressed) ||
            (mouse_clicked && ImGui::IsMouseHoveringRect(minimum, maximum))) {
            chosen = i;
        }
    }
    draw->PopClipRect();
    return chosen;
}

void CaptureImeCompositionInput(ImeComposition& composition, std::vector<ImeKeyboardText>& pending,
                                bool native_input_active, std::optional<ImeKeyboardContext> context,
                                bool capture_direct, std::vector<ImeKeyboardKey>* keys) {
    auto& io = ImGui::GetIO();
    const bool shortcut = io.KeyCtrl || io.KeyAlt || io.KeySuper;
    const bool allow_untagged_text = composition.Enabled() || context || capture_direct;
    const auto append = [&](std::string_view text, std::optional<ImeKeyboardContext> input_context,
                            const ImeKeyboardLink& link) {
        if (pending.empty() || pending.back().context != input_context ||
            pending.back().link != link) {
            pending.push_back({{}, input_context, link});
        }
        pending.back().text += text;
    };
    std::vector<bool> captured(io.InputQueueCharacters.Size);
    const auto capture = [&](int index, std::optional<ImeKeyboardContext> input_context,
                             const ImeKeyboardLink& link) {
        const auto character = io.InputQueueCharacters[index];
        const bool linked_text = keys && link && character >= 0x20 &&
                                 (!io.KeyCtrl || (io.KeyAlt && !io.ConfigMacOSXBehaviors));
        if (!native_input_active || (!allow_untagged_text && !input_context && !linked_text) ||
            (shortcut && !input_context && !linked_text &&
             (character < 0x200c || character > 0x200f))) {
            return;
        }
        char text[5]{};
        ImTextCharToUtf8(text, character);
        if (capture_direct || input_context || composition.Accepts(text) || composition.Active() ||
            linked_text || !pending.empty()) {
            append(text, input_context, link);
            captured[index] = true;
        }
    };
    int character = 0;
    for (const auto& event : ImGui::GetCurrentContext()->InputEventsTrail) {
        const auto input_context = TakeImeKeyboardEventContext(event.EventId);
        const bool stale =
            input_context && (context ? input_context->generation != context->generation
                                      : !IsCurrentImeKeyboardInput(input_context->generation));
        const auto mode = input_context ? input_context->mode : std::nullopt;
        const auto link = input_context ? input_context->link : ImeKeyboardLink{};
        if (event.Type == ImGuiInputEventType_Text) {
            if (character < io.InputQueueCharacters.Size &&
                event.Text.Char == io.InputQueueCharacters[character]) {
                if (stale) {
                    captured[character++] = true;
                } else {
                    capture(character++, mode ? mode : context, link);
                }
            }
        } else if (native_input_active && !stale) {
            if (mode) {
                append({}, mode, link);
            }
            if (keys && link && event.Type == ImGuiInputEventType_Key && event.Key.Down) {
                keys->push_back({event.Key.Key, link});
            }
        }
    }
    while (character < io.InputQueueCharacters.Size) {
        capture(character++, context, {});
    }
    for (int i = io.InputQueueCharacters.Size - 1; i >= 0; --i) {
        if (captured[i]) {
            io.InputQueueCharacters.erase(io.InputQueueCharacters.Data + i);
        }
    }
}

namespace {

enum class StickNavDirection : int {
    None = 0,
    Left = 1,
    Right = 2,
    Up = 3,
    Down = 4,
};

constexpr float kNavAxisThreshold = 0.50f;
constexpr double kStickNavInitialDelaySlow = 0.26;
constexpr double kStickNavInitialDelayFast = 0.16;
constexpr double kStickNavRepeatSlow = 0.20;
constexpr double kStickNavRepeatFast = 0.11;
constexpr double kCaretBlinkCycleSec = 1.20;
constexpr double kCaretBlinkOnSec = 0.80;

struct VirtualButtonRepeatResult {
    bool pressed = false;
    bool repeat = false;
};

struct StickNavPulseState {
    int repeat_dir = 0;
    double next_repeat_time = 0.0;
};

struct StickNavPulseResult {
    bool left = false;
    bool right = false;
    bool up = false;
    bool down = false;
    bool left_repeat = false;
    bool right_repeat = false;
    bool up_repeat = false;
    bool down_repeat = false;
};

bool IsCaretBlinkVisible() {
    const ImGuiIO& io = ImGui::GetIO();
    if (!io.ConfigInputTextCursorBlink) {
        return true;
    }
    const double phase = std::fmod(ImGui::GetTime(), kCaretBlinkCycleSec);
    return phase <= kCaretBlinkOnSec;
}

} // namespace

namespace UiShared {

constexpr float kAxisDeadzone = 0.24f;
constexpr float kPanelMoveSpeed = 900.0f; // pixels per second at full tilt

float ToAxisUnit(const s32 axis) {
    const float centered = (static_cast<float>(axis) - 128.0f) / 127.0f;
    return std::clamp(centered, -1.0f, 1.0f);
}

Input::GameController* ReadControllerState(Libraries::UserService::OrbisUserServiceUserId user_id,
                                           Input::State& out_state) {
    auto* controllers = Common::Singleton<Input::GameControllers>::Instance();

    const auto read_state = [&](u8 index) -> Input::GameController* {
        auto* controller = (*controllers)[index];
        out_state = controller->ReadState();
        return out_state.connected ? controller : nullptr;
    };

    const auto mapped = Input::GameControllers::GetControllerIndexFromUserID(user_id);
    if (mapped.has_value() && *mapped < 5) {
        if (auto* controller = read_state(*mapped)) {
            return controller;
        }
    }

    for (u8 index = 0; index < 5; ++index) {
        if (mapped.has_value() && index == *mapped) {
            continue;
        }
        if (auto* controller = read_state(index)) {
            return controller;
        }
    }
    return nullptr;
}

} // namespace UiShared

ImVec4 BrightenColor(ImU32 color, float delta) {
    ImVec4 out = ImGui::ColorConvertU32ToFloat4(color);
    out.x = std::clamp(out.x + delta, 0.0f, 1.0f);
    out.y = std::clamp(out.y + delta, 0.0f, 1.0f);
    out.z = std::clamp(out.z + delta, 0.0f, 1.0f);
    return out;
}

static ImU32 ScaleColorAlpha(ImU32 color, float alpha_scale) {
    ImVec4 c = ImGui::ColorConvertU32ToFloat4(color);
    c.w = std::clamp(c.w * alpha_scale, 0.0f, 1.0f);
    return ImGui::ColorConvertFloat4ToU32(c);
}

void TriggerSelectorPressPulse(SelectorFadeState& state, double now) {
    state.press_pulse_started_at = now;
}

float ComputePressPulseExpand(double pulse_started_at, double now, float pulse_duration_sec,
                              float max_expand_px) {
    if (pulse_started_at < 0.0 || pulse_duration_sec <= 0.0f || max_expand_px <= 0.0f) {
        return 0.0f;
    }
    const double elapsed = now - pulse_started_at;
    if (elapsed < 0.0 || elapsed >= static_cast<double>(pulse_duration_sec)) {
        return 0.0f;
    }

    const float t = static_cast<float>(elapsed / static_cast<double>(pulse_duration_sec));
    const float envelope = std::sin(t * std::numbers::pi_v<float>);
    return std::max(0.0f, envelope) * max_expand_px;
}

void UpdateSelectorFadeState(SelectorFadeState& state, ImVec2 pos, ImVec2 size, float inset,
                             float corner_radius, bool selected, double now) {
    bool next_visible = false;
    ImVec2 next_min{};
    ImVec2 next_max{};
    if (selected && size.x > inset * 2.0f && size.y > inset * 2.0f) {
        next_visible = true;
        next_min = {pos.x + inset, pos.y + inset};
        next_max = {pos.x + size.x - inset, pos.y + size.y - inset};
    }

    const bool was_visible = state.current_visible;
    if (was_visible && !next_visible) {
        state.previous_min = state.current_min;
        state.previous_max = state.current_max;
        state.previous_corner_radius = state.current_corner_radius;
        state.previous_visible = true;
        state.previous_started_at = now;
    }

    state.current_visible = next_visible;
    if (!next_visible) {
        return;
    }
    state.current_min = next_min;
    state.current_max = next_max;
    state.current_corner_radius = std::max(0.0f, corner_radius);
}

void DrawSelectorFadeState(const SelectorFadeState& state, ImDrawList* draw_list,
                           ImU32 overlay_color, ImU32 border_color, float border_thickness,
                           float fade_duration_sec, double now, float current_expand_px,
                           ImDrawFlags corners) {
    if (!draw_list) {
        return;
    }

    if (state.previous_visible && fade_duration_sec > 0.0f) {
        const double elapsed = now - state.previous_started_at;
        if (elapsed >= 0.0 && elapsed < static_cast<double>(fade_duration_sec)) {
            const float alpha =
                1.0f - static_cast<float>(elapsed / static_cast<double>(fade_duration_sec));
            if (alpha > 0.0f) {
                draw_list->AddRectFilled(state.previous_min, state.previous_max,
                                         ScaleColorAlpha(overlay_color, alpha),
                                         state.previous_corner_radius, corners);
                draw_list->AddRect(state.previous_min, state.previous_max,
                                   ScaleColorAlpha(border_color, alpha),
                                   state.previous_corner_radius, corners, border_thickness);
            }
        }
    }

    if (!state.current_visible) {
        return;
    }
    const float expand = std::max(0.0f, current_expand_px);
    const ImVec2 current_min{state.current_min.x - expand, state.current_min.y - expand};
    const ImVec2 current_max{state.current_max.x + expand, state.current_max.y + expand};
    const float corner_radius = state.current_corner_radius + expand;
    draw_list->AddRectFilled(current_min, current_max, overlay_color, corner_radius, corners);
    draw_list->AddRect(current_min, current_max, border_color, corner_radius, corners,
                       border_thickness);
}

namespace {

bool CheckImeKeyboardDictionary(const ImeKbLayoutSelection& selection, bool notify = true) {
    const auto dictionary =
        ImeDictionary::Load(EmulatorSettings.GetImeDictionaryDir(), selection.variant);
    if (!dictionary || !dictionary->Empty()) {
        return true;
    }
    if (notify) {
        const auto& profile = GetImeKeyboardLanguageProfile(selection.language, selection.variant);
        shadNotifications::QueueNotification(
            std::string("IME dictionaries unavailable for ") + profile.name +
                ".\nSelect your dumped dictionaries in Settings > Paths.",
            6.0f, shadNotifications::position::BottomRight, shadNotifications::stockIcons::Input);
    }
    return false;
}

} // namespace

ImeKbLayoutSelection ResolveInitialKbLayoutSelection(OrbisImeExtOption ext_option,
                                                     OrbisImePanelPriority panel_priority,
                                                     OrbisImeLanguage supported_languages,
                                                     OrbisImeType type) {
    ImeKbLayoutSelection selection{};
    selection.language =
        ResolveImeKeyboardLanguage(supported_languages, EmulatorSettings.GetConsoleLanguage());
    selection.variant =
        GetImeKeyboardLanguageProfile(selection.language, EmulatorSettings.GetImeKeyboardLayout())
            .variant;
    selection.input_type = type;
    selection.ext_options = ext_option;
    selection.panel_priority = panel_priority;
    selection.multiple_languages = HasMultipleImeKeyboardLanguages(supported_languages);
    if (type == OrbisImeType::Number) {
        selection.family = ImeKbLayoutFamily::Numeric;
        return selection;
    }
    const bool set_priority = True(ext_option & OrbisImeExtOption::SET_PRIORITY);
    selection.full_width =
        set_priority && True(ext_option & OrbisImeExtOption::PRIORITY_FULL_WIDTH);
    if (set_priority) {
        switch (panel_priority) {
        case OrbisImePanelPriority::Symbol:
            selection.family = ImeKbLayoutFamily::Symbols;
            break;
        case OrbisImePanelPriority::Accent:
            selection.family = ImeKbLayoutFamily::Alternate;
            break;
        case OrbisImePanelPriority::Alphabet:
        case OrbisImePanelPriority::Default:
        default:
            selection.family = ImeKbLayoutFamily::Alphabet;
            break;
        }
    }

    const bool shift_lock = set_priority && True(ext_option & OrbisImeExtOption::PRIORITY_SHIFT);
    if (shift_lock && selection.family != ImeKbLayoutFamily::Symbols) {
        selection.case_state = ImeKbCaseState::CapsLock;
    }
    return selection;
}

void InitializeImeKeyboardLanguages(ImeKeyboardLanguagePicker& picker,
                                    ImeKbLayoutSelection& selection, OrbisImeLanguage languages,
                                    OrbisImeOption options, s32 user_id) {
    const auto profiles = GetImeKeyboardLanguageProfiles();
    const auto last = GetLastImeKeyboard(user_id);
    const auto desired =
        std::ranges::find_if(profiles, [&](const auto& profile) { return profile.name == last; });
    picker.languages = GetImeInputKeyboards(languages, options, user_id);
    const auto preferred = desired != profiles.end() ? desired->variant : selection.variant;
    picker.requires_direct_input = false;
    std::erase_if(picker.languages, [&](const auto variant) {
        if (selection.input_type == OrbisImeType::Number) {
            return false;
        }
        const auto candidate = GetImeKeyboardLanguageSelection(selection, variant);
        const bool available = CheckImeKeyboardDictionary(candidate, variant == preferred);
        if (variant == preferred) {
            picker.requires_direct_input = !available;
        }
        return !available;
    });
    selection.multiple_languages =
        selection.input_type != OrbisImeType::Number && picker.languages.size() > 1;
    if (picker.languages.empty()) {
        selection.language = OrbisImeLanguage::ENGLISH_US;
        selection.variant = ImeKbVariant::English_US;
        return;
    }
    const auto variant = desired != profiles.end() ? desired->variant : selection.variant;
    auto selected = std::ranges::find(picker.languages, variant);
    const auto choose_language = [&](OrbisImeLanguage language) {
        return std::ranges::find_if(picker.languages, [&](const auto choice) {
            return GetImeKeyboardLanguageProfile(choice).language == language;
        });
    };
    if (selected == picker.languages.end()) {
        selected = choose_language(GetImeKeyboardLanguageProfile(variant).language);
    }
    if (selected == picker.languages.end()) {
        selected = choose_language(OrbisImeLanguage::ENGLISH_GB);
    }
    if (selected == picker.languages.end()) {
        selected = choose_language(OrbisImeLanguage::ENGLISH_US);
    }
    if (selected == picker.languages.end()) {
        selected = picker.languages.begin();
    }
    selection.variant = *selected;
    selection.language = GetImeKeyboardLanguageProfile(*selected).language;
}

void InitializeImeKeyboardCase(ImeKbLayoutSelection& selection, bool empty,
                               OrbisImeOption options) {
    if (!empty || selection.input_type != OrbisImeType::Default ||
        selection.case_state != ImeKbCaseState::Lower ||
        True(options & (OrbisImeOption::NO_AUTO_CAPITALIZATION | OrbisImeOption::PASSWORD))) {
        return;
    }
    switch (selection.language) {
    case OrbisImeLanguage::JAPANESE:
    case OrbisImeLanguage::KOREAN:
    case OrbisImeLanguage::SIMPLIFIED_CHINESE:
    case OrbisImeLanguage::TRADITIONAL_CHINESE:
    case OrbisImeLanguage::ARABIC:
    case OrbisImeLanguage::THAI:
        return;
    default:
        selection.case_state = ImeKbCaseState::Upper;
    }
}

bool DrawImeKeyboardLanguagePicker(ImeKeyboardLanguagePicker& picker,
                                   ImeKbLayoutSelection& selection, const ImePanelMetrics& metrics,
                                   const ImeKbGridLayout& keyboard_layout,
                                   const ImeKbDrawParams& keyboard_params, bool left, bool right,
                                   bool cross_down, bool activate, bool& cancel, bool opened,
                                   bool pointer_enabled) {
    if (!picker.IsVisible()) {
        return false;
    }
    constexpr float transition_duration = 0.12f;
    constexpr float slide_duration = 0.1f;
    constexpr float preview_scale = 0.8f;
    const auto smooth = [](float value) { return value * value * (3.0f - 2.0f * value); };
    const float delta = ImGui::GetIO().DeltaTime / transition_duration;
    picker.openness = std::clamp(picker.openness + (picker.IsOpen() ? delta : -delta), 0.0f, 1.0f);
    const float opening = smooth(picker.openness);
    const double now = ImGui::GetTime();
    if (cancel) {
        picker.index = -1;
        cancel = false;
    } else if (picker.IsOpen() && !opened && picker.openness == 1.0f &&
               now - picker.slide_started_at >= slide_duration) {
        picker.Move(static_cast<int>(right) - static_cast<int>(left));
    }
    if (picker.IsOpen() && picker.slide_target != picker.index) {
        picker.slide_origin = picker.visual_index;
        picker.slide_target = picker.index;
        picker.slide_started_at = now;
    }
    const float slide_progress = std::clamp(
        static_cast<float>((now - picker.slide_started_at) / slide_duration), 0.0f, 1.0f);
    picker.visual_index = ImLerp(picker.slide_origin, static_cast<float>(picker.slide_target),
                                 smooth(slide_progress));
    const bool interactive =
        picker.IsOpen() && !opened && picker.openness == 1.0f && slide_progress == 1.0f;
    if (!cross_down) {
        picker.activate_armed = true;
    }
    auto* draw = ImGui::GetWindowDrawList();
    const float scale = ImLerp(1.0f, preview_scale, opening);
    const ImVec2 size{keyboard_layout.size.x * scale, keyboard_layout.size.y * scale};
    const ImVec2 position{keyboard_layout.pos.x + (keyboard_layout.size.x - size.x) * 0.5f,
                          keyboard_layout.pos.y + keyboard_layout.size.y - size.y};
    const float gap = metrics.key_gap * scale * 2.0f;
    const float stride = size.x + gap;
    const ImVec2 clip_min{metrics.kb_pos.x - metrics.padding_x, metrics.predict_pos.y};
    const ImVec2 clip_max{metrics.kb_pos.x + metrics.kb_size.x + metrics.padding_x,
                          metrics.kb_pos.y + metrics.kb_size.y + metrics.padding_bottom};
    draw->PushClipRect(clip_min, clip_max, true);
    const float font_scale = ImGui::GetCurrentWindow()->FontWindowScale;
    ImGui::SetWindowFontScale(metrics.key_font_scale * scale);
    const int center = picker.IsOpen() ? picker.index : picker.slide_target;
    bool clicked_confirm = false;
    int clicked_direction = 0;
    for (int i = std::max(0, center - 2);
         i < std::min(static_cast<int>(picker.languages.size()), center + 3); ++i) {
        if (!picker.IsOpen() && i != center) {
            continue;
        }
        const float offset = picker.IsOpen() ? static_cast<float>(i) - picker.visual_index : 0.0f;
        const float card_x = position.x + offset * stride;
        if (card_x + size.x + gap < clip_min.x || card_x - gap > clip_max.x) {
            continue;
        }
        auto params = keyboard_params;
        params.selection = selection;
        if (picker.IsOpen()) {
            params.selection = GetImeKeyboardLanguageSelection(selection, picker.languages[i]);
        }
        params.layout_model = &GetImeKeyboardLayout(params.selection);
        params.allow_nav_input = params.allow_activate_input = params.allow_pointer_input = false;
        params.show_selection_highlight = false;
        auto grid = keyboard_layout;
        grid.pos = {card_x, position.y};
        grid.size = size;
        grid.cols = params.layout_model->cols;
        grid.rows = params.layout_model->rows;
        grid.key_gap_x *= scale;
        grid.key_gap_y *= scale;
        grid.corner_radius *= scale;
        grid.fixed_bottom_rows =
            std::min(static_cast<int>(params.layout_model->function_rows), grid.rows - 1);
        grid.bottom_row_h = metrics.key_h * scale;
        grid.key_h = (size.y - grid.key_gap_y * (grid.rows - 1) -
                      grid.bottom_row_h * grid.fixed_bottom_rows) /
                     (grid.rows - grid.fixed_bottom_rows);
        ImGui::PushID(i + 3000);
        ImeKbDrawState ignored;
        ImGui::PushItemFlag(ImGuiItemFlags_Disabled, true);
        DrawImeKeyboardGrid(grid, params, ignored);
        ImGui::PopItemFlag();
        const ImVec2 card_min{grid.pos.x - gap * 0.4f, grid.pos.y - gap * 0.4f};
        const ImVec2 card_max{grid.pos.x + size.x + gap * 0.4f, grid.pos.y + size.y + gap * 0.4f};
        const bool selected = i == center;
        if (!selected) {
            draw->AddRectFilled(card_min, card_max, IM_COL32(0, 0, 0, 110));
        }
        draw->AddRect(
            card_min, card_max,
            ScaleColorAlpha(selected ? IM_COL32(235, 235, 235, 255) : IM_COL32(100, 100, 100, 255),
                            opening),
            0.0f, 0, std::max(1.0f, metrics.corner_radius * 0.5f));
        ImGui::SetCursorScreenPos(card_min);
        ImGui::PushItemFlag(ImGuiItemFlags_NoNav, true);
        ImGui::InvisibleButton("##ImeLanguageCard", card_max - card_min);
        ImGui::PopItemFlag();
        if (interactive && pointer_enabled && ImGui::IsItemClicked()) {
            clicked_confirm = selected;
            clicked_direction = i < center ? -1 : i > center ? 1 : 0;
        }
        ImGui::PopID();
    }
    ImGui::SetWindowFontScale(metrics.input_font_scale * 1.05f);
    if (picker.IsOpen()) {
        const auto* label =
            GetImeKeyboardLanguageProfile(picker.languages[picker.index]).GetDisplayName();
        const ImVec2 text_size = ImGui::CalcTextSize(label);
        const float title_y = position.y - text_size.y - metrics.key_gap * 1.8f;
        draw->AddText(
            {keyboard_layout.pos.x + (keyboard_layout.size.x - text_size.x) * 0.5f, title_y},
            ScaleColorAlpha(IM_COL32(240, 240, 240, 255), opening), label);
        const float marker_width = std::max(2.0f, metrics.key_gap * 0.5f);
        const float marker_gap = marker_width * 0.5f;
        const float marker_left =
            keyboard_layout.pos.x +
            (keyboard_layout.size.x - picker.languages.size() * (marker_width + marker_gap)) * 0.5f;
        for (std::size_t i = 0; i < picker.languages.size(); ++i) {
            const ImVec2 marker{marker_left + i * (marker_width + marker_gap),
                                title_y - metrics.key_gap};
            draw->AddRectFilled(marker, {marker.x + marker_width, marker.y + 1.0f},
                                ScaleColorAlpha(i == picker.index ? IM_COL32(240, 240, 240, 255)
                                                                  : IM_COL32(100, 100, 100, 255),
                                                opening));
        }
    }
    ImGui::SetWindowFontScale(font_scale);
    draw->PopClipRect();
    if (clicked_direction != 0) {
        picker.Move(clicked_direction);
    }
    if (interactive && (clicked_confirm || (activate && picker.activate_armed))) {
        picker.Confirm(selection);
        return true;
    }
    return false;
}

bool IsImeKeyboardLayoutImplemented(OrbisImeLanguage supported_languages, OrbisImeType type) {
    if (type == OrbisImeType::Number) {
        return true;
    }
    const bool console_default = static_cast<u64>(supported_languages) == 0;
    const int console_language = EmulatorSettings.GetConsoleLanguage();
    return std::ranges::any_of(
        GetImeKeyboardLanguageProfiles(), [&](const ImeKbLanguageProfile& profile) {
            return console_default ? profile.console_language == console_language
                                   : True(supported_languages & profile.language);
        });
}

void NotifyImeKeyboardLayoutFallback(OrbisImeLanguage supported_languages, OrbisImeType type) {
    if (IsImeKeyboardLayoutImplemented(supported_languages, type)) {
        return;
    }
    const bool console_default = static_cast<u64>(supported_languages) == 0;
    const std::string requested =
        console_default ? "console language" : magic_enum::enum_flags_name(supported_languages);
    shadNotifications::QueueNotification(
        "IME keyboard layout not implemented: " + requested + ".\nUsing English (US).", 6.0f,
        shadNotifications::position::BottomRight, shadNotifications::stockIcons::Input);
}

bool IsImeDirectInputEnabled(OrbisImeLanguage supported_languages, OrbisImeType type,
                             OrbisImeDisableDevice disable_device, bool requires_direct_input) {
    return False(disable_device & OrbisImeDisableDevice::EXT_KEYBOARD) &&
           (EmulatorSettings.IsImeDirectInput() || requires_direct_input ||
            !IsImeKeyboardLayoutImplemented(supported_languages, type));
}

void InitializeDefaultOskSelectionAnchor(const ImeKbLayoutSelection& layout_selection,
                                         OrbisImeExtOption ext_option, int& pending_row,
                                         int& pending_col, int& last_row, int& last_col) {
    if (layout_selection.family == ImeKbLayoutFamily::Numeric) {
        pending_row = last_row = 0;
        pending_col = last_col = 0;
        return;
    }
    constexpr int kAlphabetLowerDefaultRow = 2;
    const int kAlphabetLowerDefaultCol = GetImeKeyboardLayout(layout_selection).cols * 4 / 10;

    const bool is_default_alphabet_lower = layout_selection.family == ImeKbLayoutFamily::Alphabet &&
                                           layout_selection.case_state == ImeKbCaseState::Lower;
    const bool game_requested_other =
        True(ext_option & OrbisImeExtOption::SET_PRIORITY) && !is_default_alphabet_lower;
    if (!is_default_alphabet_lower || game_requested_other) {
        return;
    }

    const auto& layout = GetImeKeyboardLayout(layout_selection);
    const int typing_rows =
        ImeSelectionGridIndex::ResolveTypingRows(layout.rows, layout.function_rows);
    pending_row = std::min(kAlphabetLowerDefaultRow, typing_rows - 1);
    pending_col =
        std::min(kAlphabetLowerDefaultCol, std::max(0, static_cast<int>(layout.cols) - 1));
    last_row = kAlphabetLowerDefaultRow;
    last_col = kAlphabetLowerDefaultCol;
}

void CycleKeyboardCaseState(ImeKbLayoutSelection& selection) {
    switch (selection.case_state) {
    case ImeKbCaseState::Lower:
        selection.case_state = ImeKbCaseState::Upper;
        break;
    case ImeKbCaseState::Upper:
        selection.case_state = ImeKbCaseState::CapsLock;
        break;
    case ImeKbCaseState::CapsLock:
    default:
        selection.case_state = ImeKbCaseState::Lower;
        break;
    }
}

void ToggleKeyboardFamilyMode(ImeKbLayoutSelection& selection, ImeKbLayoutFamily& alpha_family,
                              ImeKbLayoutFamily target_family) {
    const auto set_family_and_reset_page = [&](const ImeKbLayoutFamily family) {
        selection.family = family;
        selection.page = 0;
        if (family == ImeKbLayoutFamily::Alphabet || family == ImeKbLayoutFamily::Alternate) {
            alpha_family = family;
        }
    };

    if (target_family == ImeKbLayoutFamily::Symbols) {
        if (selection.family == ImeKbLayoutFamily::Symbols) {
            set_family_and_reset_page(alpha_family);
        } else {
            if (selection.family == ImeKbLayoutFamily::Alphabet ||
                selection.family == ImeKbLayoutFamily::Alternate) {
                alpha_family = selection.family;
            }
            set_family_and_reset_page(ImeKbLayoutFamily::Symbols);
        }
        return;
    }

    if (selection.family == target_family) {
        set_family_and_reset_page(ImeKbLayoutFamily::Alphabet);
    } else {
        set_family_and_reset_page(target_family);
    }
}

bool FocusKeyboardActionKeySelection(const ImeKbLayoutSelection& selection, ImeKbKeyAction action,
                                     int& out_row, int& out_col) {
    const auto& layout = GetImeKeyboardLayout(selection);
    if (!layout.keys || layout.key_count == 0) {
        return false;
    }

    for (std::size_t i = 0; i < layout.key_count; ++i) {
        const auto& key = layout.keys[i];
        if (key.action != action) {
            continue;
        }
        out_row = static_cast<int>(key.row);
        out_col = static_cast<int>(key.col);
        return true;
    }
    return false;
}

void CycleKeyboardSymbolPage(ImeKbLayoutSelection& selection) {
    if (selection.family == ImeKbLayoutFamily::Symbols) {
        selection.page = selection.page == 0 ? 1 : 0;
    }
}

void ConvertOrbisToUTF8(const char16_t* orbis_text, std::size_t orbis_text_len, char* utf8_text,
                        std::size_t utf8_text_len) {
    if (utf8_text_len == 0) {
        return;
    }

    char* out = utf8_text;
    const char* end = utf8_text + utf8_text_len - 1;
    for (std::size_t i = 0; orbis_text && i < orbis_text_len && orbis_text[i] && out < end; ++i) {
        u32 codepoint = orbis_text[i];
        if (codepoint < 0x80) {
            *out++ = static_cast<char>(codepoint);
            continue;
        }
        if (codepoint >= 0xd800 && codepoint <= 0xdbff && i + 1 < orbis_text_len &&
            orbis_text[i + 1] >= 0xdc00 && orbis_text[i + 1] <= 0xdfff) {
            codepoint = 0x10000 + ((codepoint - 0xd800) << 10) + (orbis_text[++i] - 0xdc00);
        }
        char bytes[4];
        const auto count = SDL_UCS4ToUTF8(codepoint, bytes) - bytes;
        if (count > end - out) {
            break;
        }
        out = std::copy_n(bytes, count, out);
    }
    std::fill(out, utf8_text + utf8_text_len, '\0');
}

void ConvertUTF8ToOrbis(const char* utf8_text, std::size_t utf8_text_len, char16_t* orbis_text,
                        std::size_t orbis_text_len) {
    if (orbis_text_len == 0) {
        return;
    }

    char16_t* out = orbis_text;
    const char16_t* end = orbis_text + orbis_text_len - 1;
    while (utf8_text && utf8_text_len != 0 && out < end) {
        const auto codepoint = SDL_StepUTF8(&utf8_text, &utf8_text_len);
        if (codepoint == 0) {
            break;
        }
        if (codepoint <= 0xffff) {
            *out++ = static_cast<char16_t>(codepoint);
        } else {
            if (end - out < 2) {
                break;
            }
            const auto supplementary = codepoint - 0x10000;
            *out++ = static_cast<char16_t>(0xd800 + (supplementary >> 10));
            *out++ = static_cast<char16_t>(0xdc00 + (supplementary & 0x3ff));
        }
    }
    std::fill(out, orbis_text + orbis_text_len, u'\0');
}

int Utf16CountFromUtf8Range(const char* text, const char* end) {
    if (!text || (end && end <= text)) {
        return 0;
    }
    std::size_t remaining = end ? end - text : std::strlen(text);
    int utf16_units = 0;
    while (remaining != 0) {
        const auto codepoint = SDL_StepUTF8(&text, &remaining);
        if (codepoint == 0) {
            break;
        }
        utf16_units += codepoint > 0xffff ? 2 : 1;
    }
    return utf16_units;
}

int Utf8ByteIndexFromUtf16Index(const char* text, int utf16_index) {
    if (!text || utf16_index <= 0) {
        return 0;
    }
    const char* p = text;
    std::size_t remaining = std::strlen(text);
    int count = 0;
    while (remaining != 0 && count < utf16_index) {
        const char* next = p;
        const auto codepoint = SDL_StepUTF8(&next, &remaining);
        const int utf16_units = codepoint > 0xffff ? 2 : 1;
        if (count + utf16_units > utf16_index) {
            break;
        }
        count += utf16_units;
        p = next;
    }
    return static_cast<int>(p - text);
}

std::pair<int, int> ResolveImeSelectionRange(const char* text, int size, int caret,
                                             std::pair<int, int> selection_bytes,
                                             std::optional<std::pair<int, int>> osk_selection) {
    const int len = Utf16CountFromUtf8Range(text, text ? text + size : nullptr);
    if (osk_selection) {
        const int anchor = std::clamp(osk_selection->first, 0, len);
        const int focus = std::clamp(osk_selection->second, 0, len);
        return {std::min(anchor, focus), std::max(anchor, focus)};
    }
    const int start = std::clamp(selection_bytes.first, 0, size);
    const int end = std::clamp(selection_bytes.second, start, size);
    if (start < end) {
        return {Utf16CountFromUtf8Range(text, text + start),
                Utf16CountFromUtf8Range(text, text + end)};
    }
    caret = std::clamp(caret, 0, len);
    return {caret, caret};
}

int PreviousImeCharacter(const char* text, int caret_utf16) {
    int byte = Utf8ByteIndexFromUtf16Index(text, caret_utf16);
    if (byte == 0) {
        return 0;
    }
    do {
        --byte;
    } while (byte > 0 && (static_cast<unsigned char>(text[byte]) & 0xC0u) == 0x80u);
    return Utf16CountFromUtf8Range(text, text + byte);
}

int NextImeCharacter(const char* text, int caret_utf16) {
    if (!text) {
        return 0;
    }
    const char* next = text + Utf8ByteIndexFromUtf16Index(text, caret_utf16);
    auto remaining = std::strlen(next);
    SDL_StepUTF8(&next, &remaining);
    return Utf16CountFromUtf8Range(text, next);
}

int MoveImeCaretByLine(const char* text, int caret_utf16, int direction, int& preferred_column) {
    if (!text) {
        return 0;
    }
    const int length = static_cast<int>(std::strlen(text));
    const int caret = Utf8ByteIndexFromUtf16Index(text, caret_utf16);
    int line_start = caret;
    while (line_start > 0 && text[line_start - 1] != '\n') {
        --line_start;
    }
    if (preferred_column < 0) {
        preferred_column = Utf16CountFromUtf8Range(text + line_start, text + caret);
    }
    int target_start = line_start;
    if (direction < 0) {
        if (line_start == 0) {
            return 0;
        }
        target_start = line_start - 1;
        while (target_start > 0 && text[target_start - 1] != '\n') {
            --target_start;
        }
    } else {
        while (target_start < length && text[target_start] != '\n') {
            ++target_start;
        }
        if (target_start == length) {
            return Utf16CountFromUtf8Range(text, text + length);
        }
        ++target_start;
    }
    int target_end = target_start;
    while (target_end < length && text[target_end] != '\n') {
        ++target_end;
    }
    const int column =
        std::min(preferred_column, Utf16CountFromUtf8Range(text + target_start, text + target_end));
    const char* target = text + target_start;
    return Utf16CountFromUtf8Range(text, target + Utf8ByteIndexFromUtf16Index(target, column));
}

bool IsImeCharacterAllowed(unsigned int character, OrbisImeType type,
                           OrbisImeLanguage input_languages) {
    if (character < 0x20 || (character >= 0x7f && character < 0xa0) || character > 0xffff ||
        (character >= 0xd800 && character <= 0xdfff)) {
        return false;
    }
    if (type == OrbisImeType::Number) {
        return (character >= '0' && character <= '9') || character == '.' || character == ',' ||
               character == '-';
    }
    if (type == OrbisImeType::BasicLatin || type == OrbisImeType::Url ||
        type == OrbisImeType::Mail) {
        return character >= 0x20 && character < 0x7f;
    }
    const auto has = [&](OrbisImeLanguage language) { return True(input_languages & language); };
    const auto in_range = [&](unsigned int first, unsigned int last) {
        return character >= first && character <= last;
    };
    const auto vietnamese = [&] {
        return in_range(0x0300, 0x0323) || in_range(0x1e00, 0x1eff) ||
               std::u16string_view(u"ƠơƯư₫").find(static_cast<char16_t>(character)) !=
                   std::u16string_view::npos;
    };
    const bool latin_extended =
        True(input_languages &
             static_cast<OrbisImeLanguage>(
                 kValidOrbisImeLanguageMask &
                 ~static_cast<u64>(OrbisImeLanguage::RUSSIAN | OrbisImeLanguage::JAPANESE |
                                   OrbisImeLanguage::KOREAN | OrbisImeLanguage::SIMPLIFIED_CHINESE |
                                   OrbisImeLanguage::TRADITIONAL_CHINESE |
                                   OrbisImeLanguage::ARABIC | OrbisImeLanguage::THAI |
                                   OrbisImeLanguage::GREEK | OrbisImeLanguage::UKRAINIAN)));
    if (in_range(0x20, latin_extended || type == OrbisImeType::SocialName ? 0x017e : 0x007e) ||
        (type != OrbisImeType::SocialName &&
         (std::u16string_view(u"¡¿´‘’‚“”„‹›°«»ªº×÷¤¢€£¥₩§¦µ¬·¹²³¼½¾№")
              .find(static_cast<char16_t>(character)) != std::u16string_view::npos))) {
        return true;
    }
    if (has(OrbisImeLanguage::VIETNAMESE) && vietnamese()) {
        return true;
    }
    if (has(OrbisImeLanguage::ROMANIAN) && in_range(0x0218, 0x021b)) {
        return true;
    }
    if (type == OrbisImeType::SocialName) {
        return false;
    }
    if (has(OrbisImeLanguage::JAPANESE) &&
        (kImeJapaneseCharacterBits[kImeJapaneseCharacterPages[character >> 8]]
                                  [(character & 0xff) >> 6] &
         (1ULL << (character & 63))) != 0) {
        return true;
    }
    if (True(input_languages &
             (OrbisImeLanguage::SIMPLIFIED_CHINESE | OrbisImeLanguage::TRADITIONAL_CHINESE)) &&
        character >= 0x80) {
        return true;
    }
    if (has(OrbisImeLanguage::KOREAN) &&
        (in_range(0x3130, 0x318f) || in_range(0xac00, 0xd7af) || in_range(0xff10, 0xff19) ||
         std::u16string_view(
             u"、。・ー「」！￥＃＄％＆（）＊＋，－．／：；＜＝＞？＠［＼］＾＿｀｛｜｝～")
                 .find(static_cast<char16_t>(character)) != std::u16string_view::npos)) {
        return true;
    }
    if (True(input_languages & (OrbisImeLanguage::RUSSIAN | OrbisImeLanguage::UKRAINIAN)) &&
        in_range(0x0400, 0x04ff)) {
        return true;
    }
    if (has(OrbisImeLanguage::ARABIC) && (in_range(0x0600, 0x06ff) || in_range(0x200c, 0x200f))) {
        return true;
    }
    if (has(OrbisImeLanguage::THAI) && in_range(0x0e00, 0x0e7f)) {
        return true;
    }
    if (has(OrbisImeLanguage::GREEK) && (in_range(0x0370, 0x03e1) || in_range(0x03f0, 0x03ff))) {
        return true;
    }
    return True(input_languages & (OrbisImeLanguage::CZECH | OrbisImeLanguage::ROMANIAN |
                                   OrbisImeLanguage::HUNGARIAN)) &&
           std::u16string_view(u"ˇ˘˙˛˝").find(static_cast<char16_t>(character)) !=
               std::u16string_view::npos;
}

bool DrawImeInputText(const char* label, const char* hint, char* buffer, int capacity,
                      const ImVec2& size, ImGuiInputTextFlags flags,
                      ImGuiInputTextCallback callback, void* userdata, bool password,
                      bool disable_clipboard) {
    auto& platform = ImGui::GetPlatformIO();
    const auto get_clipboard = platform.Platform_GetClipboardTextFn;
    const auto set_clipboard = platform.Platform_SetClipboardTextFn;
    if (disable_clipboard && ImGui::GetActiveID() == ImGui::GetID(label)) {
        const auto owner = ImHashStr("shadps4/ime/clipboard-disabled");
        if (ImGui::GetIO().KeyCtrl) {
            for (auto key : {ImGuiKey_C, ImGuiKey_X, ImGuiKey_V, ImGuiKey_Insert}) {
                ImGui::SetKeyOwner(key, owner, ImGuiInputFlags_LockThisFrame);
            }
        }
        if (ImGui::GetIO().KeyShift) {
            ImGui::SetKeyOwner(ImGuiKey_Insert, owner, ImGuiInputFlags_LockThisFrame);
            ImGui::SetKeyOwner(ImGuiKey_Delete, owner, ImGuiInputFlags_LockThisFrame);
        }
    }
    if (disable_clipboard) {
        platform.Platform_GetClipboardTextFn = [](ImGuiContext*) { return ""; };
        platform.Platform_SetClipboardTextFn = [](ImGuiContext*, const char*) {};
    }
    SCOPE_EXIT {
        platform.Platform_GetClipboardTextFn = get_clipboard;
        platform.Platform_SetClipboardTextFn = set_clipboard;
    };
    if (password) {
        flags |= ImGuiInputTextFlags_Password;
    }
    return ImGui::InputTextEx(label, hint, buffer, capacity, size, flags, callback, userdata);
}

std::optional<ImeKbTextEdit> GetImeJapaneseKeyEdit(const char* text, int start, int end,
                                                   ImeKbKeyAction action) {
    if (action != ImeKbKeyAction::JapaneseVoicing && action != ImeKbKeyAction::JapaneseSmall &&
        action != ImeKbKeyAction::JapanesePunctuation) {
        return std::nullopt;
    }
    constexpr std::array<std::u16string_view, 24> small = {
        u"あぁ", u"いぃ", u"うぅ", u"えぇ", u"おぉ", u"つっ", u"やゃ", u"ゆゅ",
        u"よょ", u"わゎ", u"かゕ", u"けゖ", u"アァ", u"イィ", u"ウゥ", u"エェ",
        u"オォ", u"ツッ", u"ヤャ", u"ユュ", u"ヨョ", u"ワヮ", u"カヵ", u"ケヶ",
    };
    constexpr std::array<std::u16string_view, 48> voiced = {
        u"かが",   u"きぎ",   u"くぐ",   u"けげ",   u"こご", u"さざ",   u"しじ",   u"すず",
        u"せぜ",   u"そぞ",   u"ただ",   u"ちぢ",   u"つづ", u"てで",   u"とど",   u"はばぱ",
        u"ひびぴ", u"ふぶぷ", u"へべぺ", u"ほぼぽ", u"うゔ", u"ゝゞ",   u"カガ",   u"キギ",
        u"クグ",   u"ケゲ",   u"コゴ",   u"サザ",   u"シジ", u"スズ",   u"セゼ",   u"ソゾ",
        u"タダ",   u"チヂ",   u"ツヅ",   u"テデ",   u"トド", u"ハバパ", u"ヒビピ", u"フブプ",
        u"ヘベペ", u"ホボポ", u"ウヴ",   u"ワヷ",   u"ヰヸ", u"ヱヹ",   u"ヲヺ",   u"ヽヾ",
    };
    const int length = text ? Utf16CountFromUtf8Range(text, text + std::strlen(text)) : 0;
    start = std::clamp(start, 0, length);
    end = std::clamp(end, start, length);
    const int previous = start == end ? start - 1 : start;
    unsigned int character = 0;
    if (previous >= 0 && (start == end || end == start + 1)) {
        ImTextCharFromUtf8(&character, text + Utf8ByteIndexFromUtf16Index(text, previous), nullptr);
        if (character > 0xffff) {
            character = 0;
        }
    }
    char16_t replacement = 0;
    const auto cycle = [&](std::u16string_view group) {
        const auto index = group.find(static_cast<char16_t>(character));
        if (index != std::u16string_view::npos) {
            replacement = group[(index + 1) % group.size()];
        }
    };
    if (action == ImeKbKeyAction::JapanesePunctuation) {
        cycle(u"、。？！");
        if (!replacement) {
            replacement = u'、';
        } else {
            start = previous;
        }
    } else {
        const auto groups = action == ImeKbKeyAction::JapaneseSmall
                                ? std::span<const std::u16string_view>(small)
                                : std::span<const std::u16string_view>(voiced);
        for (const auto group : groups) {
            cycle(group);
            if (replacement) {
                start = previous;
                break;
            }
        }
    }
    if (!replacement) {
        return std::nullopt;
    }
    char buffer[5]{};
    ImTextCharToUtf8(buffer, replacement);
    return ImeKbTextEdit{start, end, buffer};
}

std::string BoundImeInsertion(const char* text, int max_utf16, bool multiline, bool numeric,
                              OrbisImeType type, bool allow_tab, OrbisImeLanguage input_languages) {
    std::string result;
    if (!text) {
        return result;
    }
    for (const char* p = text; *p && max_utf16 > 0;) {
        unsigned int codepoint = 0;
        const int bytes = ImTextCharFromUtf8(&codepoint, p, nullptr);
        if (bytes <= 0) {
            break;
        }
        const char* start = p;
        p += bytes;
        if (codepoint == '\t' && allow_tab) {
            result.push_back('\t');
            --max_utf16;
            continue;
        }
        if (numeric && (codepoint < '0' || codepoint > '9') && codepoint != '.' &&
            codepoint != ',' && codepoint != '-') {
            continue;
        }
        if (codepoint == '\r' || codepoint == '\n') {
            if (codepoint == '\r' && *p == '\n') {
                ++p;
            }
            if (multiline) {
                result.push_back('\n');
                --max_utf16;
            }
            continue;
        }
        if (codepoint < ' ' || codepoint == 0x7f ||
            !IsImeCharacterAllowed(codepoint, type, input_languages)) {
            continue;
        }
        const int units = codepoint > 0xffff ? 2 : 1;
        if (units > max_utf16) {
            break;
        }
        result.append(start, static_cast<size_t>(bytes));
        max_utf16 -= units;
    }
    return result;
}

bool FilterImeText(OrbisImeTextFilter filter, std::u16string& text, u32 max_length, u32& caret,
                   bool allow_surrogate_pairs) {
    if (!filter) {
        return false;
    }
    std::array<char16_t, ORBIS_IME_MAX_TEXT_LENGTH + 1> output{};
    u32 length = std::min(max_length, ORBIS_IME_MAX_TEXT_LENGTH);
    if (filter(output.data(), &length, text.data(), static_cast<u32>(text.size())) != 0 ||
        length > max_length || length > ORBIS_IME_MAX_TEXT_LENGTH) {
        return false;
    }
    u32 count = 0;
    while (count < length && output[count]) {
        const char16_t unit = output[count++];
        if (unit >= 0xd800 && unit <= 0xdfff) {
            if (!allow_surrogate_pairs || unit > 0xdbff || count >= length ||
                output[count] < 0xdc00 || output[count] > 0xdfff) {
                return false;
            }
            ++count;
        }
    }
    std::u16string filtered(output.data(), count);
    if (filtered == text) {
        return false;
    }
    caret = std::min(caret, static_cast<u32>(text.size()));
    const bool at_end = caret == text.size();
    size_t prefix = 0;
    while (prefix < text.size() && prefix < filtered.size() && text[prefix] == filtered[prefix]) {
        ++prefix;
    }
    size_t suffix = 0;
    while (suffix < text.size() - prefix && suffix < filtered.size() - prefix &&
           text[text.size() - suffix - 1] == filtered[filtered.size() - suffix - 1]) {
        ++suffix;
    }
    if (at_end) {
        caret = count;
    } else if (caret > prefix) {
        caret =
            static_cast<u32>(caret >= text.size() - suffix
                                 ? filtered.size() - std::min<size_t>(text.size() - caret, suffix)
                                 : filtered.size() - suffix);
    }
    caret = std::min(caret, count);
    if (caret < count && filtered[caret] >= 0xdc00 && filtered[caret] <= 0xdfff) {
        --caret;
    }
    text = std::move(filtered);
    return true;
}

void InsertImeInputNewline(ImGuiInputTextCallbackData* data, int max_utf16) {
    const bool selected_text = data->SelectionStart != data->SelectionEnd;
    const int start =
        selected_text ? std::min(data->SelectionStart, data->SelectionEnd) : data->CursorPos;
    const int end = selected_text ? std::max(data->SelectionStart, data->SelectionEnd) : start;
    const int length = Utf16CountFromUtf8Range(data->Buf, data->Buf + data->BufTextLen);
    const int selected = Utf16CountFromUtf8Range(data->Buf + start, data->Buf + end);
    if (length - selected >= max_utf16) {
        return;
    }
    if (end > start) {
        data->DeleteChars(start, end - start);
    }
    data->CursorPos = start;
    data->SelectionStart = data->SelectionEnd = start;
    data->InsertChars(start, "\n");
}

bool RejectInputCharByUtf16Limit(const ImGuiInputTextCallbackData* data, int max_utf16) {
    if (!data || max_utf16 < 0 || data->EventChar == 0) {
        return false;
    }
    ImGuiContext* g = data->Ctx;
    if (!g) {
        return false;
    }
    ImGuiInputTextState* st = &g->InputTextState;
    if (!st || !st->TextSrc) {
        return false;
    }

    const int cur_units = Utf16CountFromUtf8Range(st->TextSrc, st->TextSrc + st->TextLen);
    int selected_units = 0;
    if (st->HasSelection()) {
        const int first = st->GetSelectionStart();
        const int last = st->GetSelectionEnd();
        const auto [sel_begin, sel_end] = std::minmax(first, last);
        selected_units = Utf16CountFromUtf8Range(st->TextSrc + sel_begin, st->TextSrc + sel_end);
    }

    const int incoming_units = data->EventChar > 0xFFFF ? 2 : 1;
    const int remaining_units = max_utf16 - (cur_units - selected_units);
    return remaining_units < incoming_units;
}

bool ClampInputBufferToUtf16Limit(ImGuiInputTextCallbackData* data, int max_utf16) {
    if (!data || max_utf16 < 0) {
        return false;
    }
    const int utf16_len = Utf16CountFromUtf8Range(data->Buf, data->Buf + data->BufTextLen);
    if (utf16_len <= max_utf16) {
        return false;
    }

    const int keep_bytes = Utf8ByteIndexFromUtf16Index(data->Buf, max_utf16);
    if (keep_bytes < data->BufTextLen) {
        data->DeleteChars(keep_bytes, data->BufTextLen - keep_bytes);
    }
    data->CursorPos = std::clamp(data->CursorPos, 0, data->BufTextLen);
    data->SelectionStart = std::clamp(data->SelectionStart, 0, data->BufTextLen);
    data->SelectionEnd = std::clamp(data->SelectionEnd, 0, data->BufTextLen);
    return true;
}

void DrawInactiveCaretOverlay(ImGuiID input_id, const ImRect& frame_rect, const char* text,
                              int caret_byte, int selection_start_byte, int selection_end_byte,
                              bool multiline, bool password) {
    if (!text) {
        return;
    }

    std::string masked;
    if (password) {
        const int length = static_cast<int>(std::strlen(text));
        caret_byte = Utf16CountFromUtf8Range(text, text + std::clamp(caret_byte, 0, length));
        selection_start_byte =
            Utf16CountFromUtf8Range(text, text + std::clamp(selection_start_byte, 0, length));
        selection_end_byte =
            Utf16CountFromUtf8Range(text, text + std::clamp(selection_end_byte, 0, length));
        masked.assign(Utf16CountFromUtf8Range(text), '*');
        text = masked.c_str();
    }
    const auto& style = ImGui::GetStyle();
    auto* window = ImGui::GetCurrentWindow();
    auto* draw_list = window->DrawList;
    auto origin = frame_rect.Min + style.FramePadding;
    auto clip = frame_rect;
    clip.ClipWith(window->ClipRect);
    float font_size = ImGui::GetFontSize();
    if (multiline) {
        const auto& children = window->DC.ChildWindows;
        const auto child = std::ranges::find(children, input_id, &ImGuiWindow::ChildId);
        if (child == children.end()) {
            return;
        }
        origin = (*child)->DC.CursorStartPos + style.FramePadding;
        clip.ClipWith((*child)->ClipRect);
        font_size = (*child)->FontRefSize;
        draw_list = (*child)->DrawList;
    }

    const int length = static_cast<int>(std::strlen(text));
    const char* text_end = text + length;
    const int selection_start =
        std::clamp(std::min(selection_start_byte, selection_end_byte), 0, length);
    const int selection_end =
        std::clamp(std::max(selection_start_byte, selection_end_byte), 0, length);
    const auto measure = [&](const char* start, const char* end) {
        return ImFontCalcTextSizeEx(ImGui::GetFont(), font_size, FLT_MAX, 0.0f, start, end,
                                    text_end, nullptr, nullptr, ImDrawTextFlags_WrapKeepBlanks)
            .x;
    };
    if (clip.IsInverted()) {
        return;
    }
    if (selection_start < selection_end) {
        const char* first = text + selection_start;
        const char* last = text + selection_end;
        const ImU32 color = ImGui::GetColorU32(ImGuiCol_TextSelectedBg);
        float y = origin.y;
        draw_list->PushClipRect(clip.Min, clip.Max, true);
        for (const char* start = text; start < last && y < clip.Max.y; y += font_size) {
            const char* newline = multiline ? std::strchr(start, '\n') : nullptr;
            const char* end = newline ? newline : text_end;
            if (first <= end && y + font_size > clip.Min.y) {
                const float left = origin.x + measure(start, std::max(start, first));
                float right = origin.x + measure(start, std::min(end, last));
                if (newline && last > newline) {
                    right += font_size * 0.25f;
                }
                draw_list->AddRectFilled({left, y}, {right, y + font_size}, color);
            }
            if (!newline) {
                break;
            }
            start = newline + 1;
        }
        draw_list->PopClipRect();
        return;
    }
    if (!IsCaretBlinkVisible()) {
        return;
    }
    const char* caret = text + std::clamp(caret_byte, 0, length);
    const char* line_start = text;
    int line = 0;
    if (multiline) {
        for (const char* p = text; p < caret; ++p) {
            if (*p == '\n') {
                line_start = p + 1;
                ++line;
            }
        }
    }
    const float advance = measure(line_start, caret);
    const float x = ImTrunc(origin.x + advance);
    const float baseline = ImTrunc(origin.y + (line + 1) * font_size);
    const ImRect cursor{x, baseline - font_size + 0.5f, x + 1.0f, baseline - 1.5f};
    if (cursor.Overlaps(clip)) {
        draw_list->PushClipRect(clip.Min, clip.Max, true);
        draw_list->AddLineV(x, cursor.Min.y, cursor.Max.y,
                            ImGui::GetColorU32(ImGuiCol_InputTextCursor),
                            style.InputTextCursorSize);
        draw_list->PopClipRect();
    }
}

static float ApplyAxisDeadzone(float v) {
    const float av = std::abs(v);
    if (av <= UiShared::kAxisDeadzone) {
        return 0.0f;
    }
    const float scaled = (av - UiShared::kAxisDeadzone) / (1.0f - UiShared::kAxisDeadzone);
    return std::copysign(std::clamp(scaled, 0.0f, 1.0f), v);
}

void ImeGyroPointer::Update(ImVec2 angular_velocity, float delta_time, ImVec2 minimum,
                            ImVec2 maximum) {
    if (!active || !std::isfinite(delta_time) || delta_time <= 0.0f) {
        return;
    }
    const float elapsed = std::min(delta_time, 0.05f);
    const auto integrate = [elapsed](float position, float velocity, float min, float max) {
        if (std::isfinite(velocity) && std::abs(velocity) > 0.01f) {
            position += velocity * elapsed * 1.5f;
        }
        return std::clamp(position, min, max);
    };
    position = {integrate(position.x, angular_velocity.x, minimum.x, maximum.x),
                integrate(position.y, angular_velocity.y, minimum.y, maximum.y)};
}

static u32 RemapOskFaceButtons(u32 buttons, bool circle_enter) {
    using Button = Libraries::Pad::OrbisPadButtonDataOffset;
    constexpr u32 cross = static_cast<u32>(Button::Cross);
    constexpr u32 circle = static_cast<u32>(Button::Circle);
    if (circle_enter && ((buttons & cross) != 0) != ((buttons & circle) != 0)) {
        buttons ^= cross | circle;
    }
    return buttons;
}

VirtualPadSnapshot ReadVirtualPadSnapshot(Libraries::UserService::OrbisUserServiceUserId user_id,
                                          float delta_time, bool include_imgui_fallback) {
    VirtualPadSnapshot snapshot{};
    constexpr u32 kMaskLeft = static_cast<u32>(Libraries::Pad::OrbisPadButtonDataOffset::Left);
    constexpr u32 kMaskRight = static_cast<u32>(Libraries::Pad::OrbisPadButtonDataOffset::Right);
    constexpr u32 kMaskUp = static_cast<u32>(Libraries::Pad::OrbisPadButtonDataOffset::Up);
    constexpr u32 kMaskDown = static_cast<u32>(Libraries::Pad::OrbisPadButtonDataOffset::Down);
    constexpr u32 kMaskCross = static_cast<u32>(Libraries::Pad::OrbisPadButtonDataOffset::Cross);
    constexpr u32 kMaskTriangle =
        static_cast<u32>(Libraries::Pad::OrbisPadButtonDataOffset::Triangle);
    constexpr u32 kMaskSquare = static_cast<u32>(Libraries::Pad::OrbisPadButtonDataOffset::Square);
    constexpr u32 kMaskCircle = static_cast<u32>(Libraries::Pad::OrbisPadButtonDataOffset::Circle);
    constexpr u32 kMaskL1 = static_cast<u32>(Libraries::Pad::OrbisPadButtonDataOffset::L1);
    constexpr u32 kMaskR1 = static_cast<u32>(Libraries::Pad::OrbisPadButtonDataOffset::R1);
    constexpr u32 kMaskL2 = static_cast<u32>(Libraries::Pad::OrbisPadButtonDataOffset::L2);
    constexpr u32 kMaskR2 = static_cast<u32>(Libraries::Pad::OrbisPadButtonDataOffset::R2);
    constexpr u32 kMaskL3 = static_cast<u32>(Libraries::Pad::OrbisPadButtonDataOffset::L3);
    constexpr u32 kMaskR3 = static_cast<u32>(Libraries::Pad::OrbisPadButtonDataOffset::R3);
    constexpr float kTriggerButtonThreshold = 0.25f;

    float lx = 0.0f;
    float ly = 0.0f;
    float rx = 0.0f;
    float ry = 0.0f;
    float l2_analog = 0.0f;
    float r2_analog = 0.0f;
    u32 buttons = 0;
    Input::State state{};
    snapshot.circle_enter = EmulatorSettings.IsCircleEnter();
    snapshot.controller = UiShared::ReadControllerState(user_id, state);
    if (snapshot.controller) {
        snapshot.angular_velocity = {-state.angularVelocity.y, -state.angularVelocity.x};
        buttons = RemapOskFaceButtons(static_cast<u32>(state.buttonsState), snapshot.circle_enter);
        lx = ApplyAxisDeadzone(
            UiShared::ToAxisUnit(state.axes[static_cast<std::size_t>(Input::Axis::LeftX)]));
        ly = ApplyAxisDeadzone(
            UiShared::ToAxisUnit(state.axes[static_cast<std::size_t>(Input::Axis::LeftY)]));
        rx = ApplyAxisDeadzone(
            UiShared::ToAxisUnit(state.axes[static_cast<std::size_t>(Input::Axis::RightX)]));
        ry = ApplyAxisDeadzone(
            UiShared::ToAxisUnit(state.axes[static_cast<std::size_t>(Input::Axis::RightY)]));
        l2_analog = std::clamp(
            static_cast<float>(state.axes[static_cast<std::size_t>(Input::Axis::TriggerLeft)]) /
                255.0f,
            0.0f, 1.0f);
        r2_analog = std::clamp(
            static_cast<float>(state.axes[static_cast<std::size_t>(Input::Axis::TriggerRight)]) /
                255.0f,
            0.0f, 1.0f);
    }

    if (include_imgui_fallback) {
        const float imgui_lx =
            ApplyAxisDeadzone(ImGui::GetKeyData(ImGuiKey_GamepadLStickRight)->AnalogValue -
                              ImGui::GetKeyData(ImGuiKey_GamepadLStickLeft)->AnalogValue);
        const float imgui_ly =
            ApplyAxisDeadzone(ImGui::GetKeyData(ImGuiKey_GamepadLStickDown)->AnalogValue -
                              ImGui::GetKeyData(ImGuiKey_GamepadLStickUp)->AnalogValue);
        const float imgui_rx =
            ApplyAxisDeadzone(ImGui::GetKeyData(ImGuiKey_GamepadRStickRight)->AnalogValue -
                              ImGui::GetKeyData(ImGuiKey_GamepadRStickLeft)->AnalogValue);
        const float imgui_ry =
            ApplyAxisDeadzone(ImGui::GetKeyData(ImGuiKey_GamepadRStickDown)->AnalogValue -
                              ImGui::GetKeyData(ImGuiKey_GamepadRStickUp)->AnalogValue);
        const float imgui_l2 =
            std::clamp(ImGui::GetKeyData(ImGuiKey_GamepadL2)->AnalogValue, 0.0f, 1.0f);
        const float imgui_r2 =
            std::clamp(ImGui::GetKeyData(ImGuiKey_GamepadR2)->AnalogValue, 0.0f, 1.0f);

        if (std::abs(imgui_lx) > std::abs(lx)) {
            lx = imgui_lx;
        }
        if (std::abs(imgui_ly) > std::abs(ly)) {
            ly = imgui_ly;
        }
        if (std::abs(imgui_rx) > std::abs(rx)) {
            rx = imgui_rx;
        }
        if (std::abs(imgui_ry) > std::abs(ry)) {
            ry = imgui_ry;
        }
        l2_analog = std::max(l2_analog, imgui_l2);
        r2_analog = std::max(r2_analog, imgui_r2);

        const auto merge_imgui_button = [&](const ImGuiKey key, const u32 mask) {
            if (ImGui::IsKeyDown(key)) {
                buttons |= mask;
            }
        };
        merge_imgui_button(ImGuiKey_GamepadDpadLeft, kMaskLeft);
        merge_imgui_button(ImGuiKey_GamepadDpadRight, kMaskRight);
        merge_imgui_button(ImGuiKey_GamepadDpadUp, kMaskUp);
        merge_imgui_button(ImGuiKey_GamepadDpadDown, kMaskDown);
        merge_imgui_button(ImGuiKey_GamepadFaceDown, kMaskCross);
        merge_imgui_button(ImGuiKey_GamepadFaceUp, kMaskTriangle);
        merge_imgui_button(ImGuiKey_GamepadFaceLeft, kMaskSquare);
        merge_imgui_button(ImGuiKey_GamepadFaceRight, kMaskCircle);
        merge_imgui_button(ImGuiKey_GamepadL1, kMaskL1);
        merge_imgui_button(ImGuiKey_GamepadR1, kMaskR1);
        merge_imgui_button(ImGuiKey_GamepadL3, kMaskL3);
        merge_imgui_button(ImGuiKey_GamepadR3, kMaskR3);
        if (l2_analog >= kTriggerButtonThreshold) {
            buttons |= kMaskL2;
        }
        if (r2_analog >= kTriggerButtonThreshold) {
            buttons |= kMaskR2;
        }
    }

    snapshot.buttons = buttons;
    snapshot.left_stick = {lx, ly};
    snapshot.l2_analog = l2_analog;

    if (delta_time > 0.0f) {
        snapshot.panel_delta = {rx * UiShared::kPanelMoveSpeed * delta_time,
                                ry * UiShared::kPanelMoveSpeed * delta_time};
    }
    return snapshot;
}

void ConsumeOskFinishButtonsForGuest(const VirtualPadSnapshot& snapshot, bool cancel_shortcut,
                                     bool trigger_shortcut) {
    using Button = Libraries::Pad::OrbisPadButtonDataOffset;
    const u32 button_mask =
        static_cast<u32>(cancel_shortcut ? Button::Cross | Button::Circle : Button::Cross);
    const u32 buttons =
        trigger_shortcut ? static_cast<u32>(Button::R2) : snapshot.buttons & button_mask;
    if (snapshot.controller && buttons != 0) {
        snapshot.controller->ConsumeButtonsForGuest(
            static_cast<Button>(RemapOskFaceButtons(buttons, snapshot.circle_enter)));
    }
}

static StickNavDirection ResolveStickNavDirection(float lx, float ly, float* strength) {
    const float abs_x = std::abs(lx);
    const float abs_y = std::abs(ly);
    if (abs_x < kNavAxisThreshold && abs_y < kNavAxisThreshold) {
        if (strength) {
            *strength = 0.0f;
        }
        return StickNavDirection::None;
    }

    if (abs_x >= abs_y) {
        if (strength) {
            *strength = abs_x;
        }
        return (lx < 0.0f) ? StickNavDirection::Left : StickNavDirection::Right;
    }

    if (strength) {
        *strength = abs_y;
    }
    return (ly < 0.0f) ? StickNavDirection::Up : StickNavDirection::Down;
}

static VirtualButtonRepeatResult ProcessRepeatButton(bool down, bool edge_pressed, double now,
                                                     double repeat_delay, double repeat_rate,
                                                     bool& prev_down_state,
                                                     double& next_repeat_time) {
    VirtualButtonRepeatResult result{};
    if (!down) {
        prev_down_state = false;
        next_repeat_time = 0.0;
        return result;
    }

    if (!prev_down_state) {
        prev_down_state = true;
        next_repeat_time = now + repeat_delay;
        result.pressed = edge_pressed;
        return result;
    }

    if (edge_pressed) {
        next_repeat_time = now + repeat_delay;
        result.pressed = true;
        return result;
    }

    if (repeat_rate <= 0.0) {
        return result;
    }

    if (now >= next_repeat_time) {
        next_repeat_time = now + repeat_rate;
        result.pressed = true;
        result.repeat = true;
    }
    return result;
}

static bool IsStickDirectionEdgePressed(StickNavDirection direction, bool left_edge,
                                        bool right_edge, bool up_edge, bool down_edge) {
    switch (direction) {
    case StickNavDirection::Left:
        return left_edge;
    case StickNavDirection::Right:
        return right_edge;
    case StickNavDirection::Up:
        return up_edge;
    case StickNavDirection::Down:
        return down_edge;
    case StickNavDirection::None:
    default:
        return false;
    }
}

static StickNavPulseResult ProcessStickNavPulse(bool enabled, StickNavDirection direction,
                                                float strength, bool direction_edge_pressed,
                                                StickNavPulseState& state, double now) {
    StickNavPulseResult result{};
    if (!enabled || direction == StickNavDirection::None) {
        state.repeat_dir = 0;
        state.next_repeat_time = 0.0;
        return result;
    }

    const float t =
        std::clamp((strength - kNavAxisThreshold) / (1.0f - kNavAxisThreshold), 0.0f, 1.0f);
    const double initial_delay =
        std::lerp(kStickNavInitialDelaySlow, kStickNavInitialDelayFast, static_cast<double>(t));
    const double repeat_interval =
        std::lerp(kStickNavRepeatSlow, kStickNavRepeatFast, static_cast<double>(t));

    const int dir_id = static_cast<int>(direction);
    const int prev_dir = state.repeat_dir;
    bool pulse = false;
    bool pulse_repeat = false;

    if (prev_dir != dir_id) {
        // Treat direction changes before the pending repeat tick as fast-rotate input.
        const bool fast_rotate_change = (prev_dir != 0) && (now < state.next_repeat_time);
        state.repeat_dir = dir_id;
        state.next_repeat_time = now + initial_delay;
        pulse = (prev_dir == 0) || direction_edge_pressed || fast_rotate_change;
    } else if (direction_edge_pressed) {
        pulse = true;
        state.next_repeat_time = now + initial_delay;
    } else if (now >= state.next_repeat_time) {
        pulse = true;
        pulse_repeat = true;
        state.next_repeat_time = now + repeat_interval;
    }

    if (!pulse) {
        return result;
    }

    switch (direction) {
    case StickNavDirection::Left:
        result.left = true;
        result.left_repeat = pulse_repeat;
        break;
    case StickNavDirection::Right:
        result.right = true;
        result.right_repeat = pulse_repeat;
        break;
    case StickNavDirection::Up:
        result.up = true;
        result.up_repeat = pulse_repeat;
        break;
    case StickNavDirection::Down:
        result.down = true;
        result.down_repeat = pulse_repeat;
        break;
    case StickNavDirection::None:
    default:
        break;
    }
    return result;
}

OskVirtualPadInputView::OskVirtualPadInputView(const OskPadInputFrame& input_frame,
                                               const ImGuiIO& io)
    : frame(input_frame), repeat_delay(static_cast<double>(io.KeyRepeatDelay)),
      repeat_rate(static_cast<double>(io.KeyRepeatRate)) {}

bool OskVirtualPadInputView::Down(Libraries::Pad::OrbisPadButtonDataOffset button) const {
    return (frame.virtual_buttons & static_cast<u32>(button)) != 0;
}

bool OskVirtualPadInputView::Pressed(Libraries::Pad::OrbisPadButtonDataOffset button) const {
    const u32 mask = static_cast<u32>(button);
    return (frame.virtual_buttons & mask) != 0 && (frame.prev_virtual_buttons & mask) == 0;
}

bool OskVirtualPadInputView::RepeatPressed(Libraries::Pad::OrbisPadButtonDataOffset button,
                                           bool& prev_down_state, double& next_repeat_time,
                                           bool* out_repeat) const {
    const VirtualButtonRepeatResult result =
        ProcessRepeatButton(Down(button), Pressed(button), ImGui::GetTime(), repeat_delay,
                            repeat_rate, prev_down_state, next_repeat_time);
    if (out_repeat) {
        *out_repeat = result.repeat;
    }
    return result.pressed;
}

static void ResetOskShortcutRepeatState(OskShortcutRepeatState& state) {
    state.prev_square_down = false;
    state.prev_l1_down = false;
    state.prev_r1_down = false;
    state.l2_shortcut_armed = true;
    state.square_next_repeat_time = 0.0;
    state.l1_next_repeat_time = 0.0;
    state.r1_next_repeat_time = 0.0;
    state.triangle_next_repeat_time = 0.0;
}

static bool ConsumeTriggerShortcutPress(bool trigger_down, bool trigger_edge_pressed,
                                        float trigger_analog_value, bool& shortcut_armed) {
    // Require clear release before accepting another trigger shortcut press.
    constexpr float kTriggerReleaseThreshold = 0.20f;
    if (!trigger_down && trigger_analog_value <= kTriggerReleaseThreshold) {
        shortcut_armed = true;
    }
    if (!shortcut_armed || !trigger_edge_pressed) {
        return false;
    }
    shortcut_armed = false;
    return true;
}

OskShortcutActionResult EvaluateOskShortcutAction(bool allow_osk_shortcuts, bool menu_modal,
                                                  bool evaluate_action,
                                                  const OskPadInputFrame& panel_input,
                                                  const OskVirtualPadInputView& virtual_pad_input,
                                                  u32 prev_virtual_buttons,
                                                  const ImeKbLayoutSelection& selection,
                                                  OskShortcutRepeatState& repeat_state) {
    OskShortcutActionResult result{};
    if (!(allow_osk_shortcuts && !menu_modal)) {
        ResetOskShortcutRepeatState(repeat_state);
        return result;
    }
    if (!evaluate_action) {
        return result;
    }

    constexpr u32 kMaskTriangle =
        static_cast<u32>(Libraries::Pad::OrbisPadButtonDataOffset::Triangle);

    const bool l1_down = virtual_pad_input.Down(Libraries::Pad::OrbisPadButtonDataOffset::L1);
    const bool l1_edge_pressed =
        virtual_pad_input.Pressed(Libraries::Pad::OrbisPadButtonDataOffset::L1);
    const bool l1_repeat_pressed = virtual_pad_input.RepeatPressed(
        Libraries::Pad::OrbisPadButtonDataOffset::L1, repeat_state.prev_l1_down,
        repeat_state.l1_next_repeat_time);

    const bool square_down =
        virtual_pad_input.Down(Libraries::Pad::OrbisPadButtonDataOffset::Square);
    const bool square_edge_pressed =
        virtual_pad_input.Pressed(Libraries::Pad::OrbisPadButtonDataOffset::Square);
    const bool square_repeat_pressed = virtual_pad_input.RepeatPressed(
        Libraries::Pad::OrbisPadButtonDataOffset::Square, repeat_state.prev_square_down,
        repeat_state.square_next_repeat_time);

    const bool r1_repeat_pressed = virtual_pad_input.RepeatPressed(
        Libraries::Pad::OrbisPadButtonDataOffset::R1, repeat_state.prev_r1_down,
        repeat_state.r1_next_repeat_time);

    const bool clear_all_shortcut_pressed =
        (l1_down && square_edge_pressed) || (square_down && l1_edge_pressed);

    const bool l2_down = virtual_pad_input.Down(Libraries::Pad::OrbisPadButtonDataOffset::L2);
    const bool l2_edge_pressed =
        virtual_pad_input.Pressed(Libraries::Pad::OrbisPadButtonDataOffset::L2);
    const float l2_analog = std::max(panel_input.l2_analog, l2_down ? 1.0f : 0.0f);
    const bool l2_pressed = ConsumeTriggerShortcutPress(l2_down, l2_edge_pressed, l2_analog,
                                                        repeat_state.l2_shortcut_armed);

    const bool tri_down =
        virtual_pad_input.Down(Libraries::Pad::OrbisPadButtonDataOffset::Triangle);
    const bool tri_edge_pressed =
        virtual_pad_input.Pressed(Libraries::Pad::OrbisPadButtonDataOffset::Triangle);
    bool prev_virtual_triangle_down = (prev_virtual_buttons & kMaskTriangle) != 0;
    const bool tri_pressed = virtual_pad_input.RepeatPressed(
        Libraries::Pad::OrbisPadButtonDataOffset::Triangle, prev_virtual_triangle_down,
        repeat_state.triangle_next_repeat_time);
    const bool tri_space_pressed = tri_pressed && !l2_down;

    const bool numeric = selection.family == ImeKbLayoutFamily::Numeric;
    const bool symbols_shortcut_pressed =
        !numeric && ((l2_down && tri_edge_pressed) || (tri_down && l2_pressed));
    if (symbols_shortcut_pressed) {
        result.action = ImeKbKeyAction::SymbolsMode;
    } else if (!numeric && tri_space_pressed) {
        result.action = ImeKbKeyAction::Space;
        result.repeat = !tri_edge_pressed;
    } else if (!numeric && selection.family != ImeKbLayoutFamily::Symbols &&
               virtual_pad_input.Pressed(Libraries::Pad::OrbisPadButtonDataOffset::L3)) {
        result.action = ImeKbKeyAction::AlternateMode;
    } else if (virtual_pad_input.Pressed(Libraries::Pad::OrbisPadButtonDataOffset::R2)) {
        result.action = ImeKbKeyAction::Done;
    } else if (clear_all_shortcut_pressed) {
        result.clear_all = true;
    } else if (square_repeat_pressed) {
        result.action = ImeKbKeyAction::Backspace;
        result.repeat = !square_edge_pressed;
    } else if (l1_repeat_pressed) {
        result.action = ImeKbKeyAction::ArrowLeft;
        result.repeat = !l1_edge_pressed;
    } else if (r1_repeat_pressed) {
        result.action = ImeKbKeyAction::ArrowRight;
        result.repeat = !virtual_pad_input.Pressed(Libraries::Pad::OrbisPadButtonDataOffset::R1);
    } else if (!numeric && !True(selection.ext_options & OrbisImeExtOption::DISABLE_POINTER) &&
               virtual_pad_input.Pressed(Libraries::Pad::OrbisPadButtonDataOffset::R3)) {
        result.action = ImeKbKeyAction::Gyro;
    } else if (!numeric && selection.family != ImeKbLayoutFamily::Symbols && l2_pressed) {
        result.action = ImeKbKeyAction::Shift;
    }
    if (result.action != ImeKbKeyAction::None) {
        const auto& model = GetImeKeyboardLayout(selection);
        const std::span keys(model.keys, model.key_count);
        if (std::ranges::none_of(keys,
                                 [&](const auto& key) { return key.action == result.action; })) {
            result.action = ImeKbKeyAction::None;
        }
    }
    return result;
}

namespace {

bool IsVirtualPadButtonDown(const u32 buttons, const u32 button_mask) {
    return (buttons & button_mask) != 0;
}

bool IsVirtualPadButtonPressed(const u32 buttons, const u32 prev_buttons, const u32 button_mask) {
    return IsVirtualPadButtonDown(buttons, button_mask) &&
           !IsVirtualPadButtonDown(prev_buttons, button_mask);
}

VirtualButtonRepeatResult ProcessVirtualPadButtonRepeat(const u32 buttons, const u32 prev_buttons,
                                                        const u32 button_mask, const double now,
                                                        const double repeat_delay,
                                                        const double repeat_rate,
                                                        bool& prev_down_state,
                                                        double& next_repeat_time) {
    return ProcessRepeatButton(IsVirtualPadButtonDown(buttons, button_mask),
                               IsVirtualPadButtonPressed(buttons, prev_buttons, button_mask), now,
                               repeat_delay, repeat_rate, prev_down_state, next_repeat_time);
}

} // namespace

OskPadInputFrame ComputeOskPadInputFrame(const VirtualPadSnapshot& virtual_pad,
                                         bool allow_osk_shortcuts, bool first_render,
                                         OskPadInputState& state) {
    constexpr u32 kMaskLeft = static_cast<u32>(Libraries::Pad::OrbisPadButtonDataOffset::Left);
    constexpr u32 kMaskRight = static_cast<u32>(Libraries::Pad::OrbisPadButtonDataOffset::Right);
    constexpr u32 kMaskUp = static_cast<u32>(Libraries::Pad::OrbisPadButtonDataOffset::Up);
    constexpr u32 kMaskDown = static_cast<u32>(Libraries::Pad::OrbisPadButtonDataOffset::Down);
    constexpr u32 kMaskCross = static_cast<u32>(Libraries::Pad::OrbisPadButtonDataOffset::Cross);
    constexpr u32 kMaskTriangle =
        static_cast<u32>(Libraries::Pad::OrbisPadButtonDataOffset::Triangle);
    constexpr u32 kMaskSquare = static_cast<u32>(Libraries::Pad::OrbisPadButtonDataOffset::Square);
    constexpr u32 kMaskCircle = static_cast<u32>(Libraries::Pad::OrbisPadButtonDataOffset::Circle);
    constexpr u32 kMaskL1 = static_cast<u32>(Libraries::Pad::OrbisPadButtonDataOffset::L1);
    constexpr u32 kMaskR1 = static_cast<u32>(Libraries::Pad::OrbisPadButtonDataOffset::R1);
    constexpr u32 kMaskL2 = static_cast<u32>(Libraries::Pad::OrbisPadButtonDataOffset::L2);
    constexpr u32 kMaskR2 = static_cast<u32>(Libraries::Pad::OrbisPadButtonDataOffset::R2);
    constexpr u32 kMaskL3 = static_cast<u32>(Libraries::Pad::OrbisPadButtonDataOffset::L3);
    constexpr u32 kMaskR3 = static_cast<u32>(Libraries::Pad::OrbisPadButtonDataOffset::R3);

    OskPadInputFrame frame{};
    frame.virtual_buttons = virtual_pad.buttons;
    frame.prev_virtual_buttons = first_render ? frame.virtual_buttons : state.prev_virtual_buttons;
    frame.l2_analog = virtual_pad.l2_analog;

    const auto virtual_down = [&](const u32 mask) {
        return IsVirtualPadButtonDown(frame.virtual_buttons, mask);
    };
    const auto virtual_pressed = [&](const u32 mask) {
        return IsVirtualPadButtonPressed(frame.virtual_buttons, frame.prev_virtual_buttons, mask);
    };

    const ImGuiIO& io = ImGui::GetIO();
    const double now = ImGui::GetTime();
    const double repeat_delay = static_cast<double>(io.KeyRepeatDelay);
    const double repeat_rate = static_cast<double>(io.KeyRepeatRate);

    frame.cross_down = virtual_down(kMaskCross);

    bool prev_virtual_cross_hold_down =
        IsVirtualPadButtonDown(frame.prev_virtual_buttons, kMaskCross);
    const VirtualButtonRepeatResult virtual_cross_repeat = ProcessRepeatButton(
        virtual_down(kMaskCross), virtual_pressed(kMaskCross), now, repeat_delay, repeat_rate,
        prev_virtual_cross_hold_down, state.virtual_cross_next_repeat_time);

    frame.panel_activate_pressed_raw = virtual_pressed(kMaskCross);
    frame.panel_activate_repeat_raw = virtual_cross_repeat.repeat;

    const VirtualButtonRepeatResult virtual_nav_left = ProcessVirtualPadButtonRepeat(
        frame.virtual_buttons, frame.prev_virtual_buttons, kMaskLeft, now, repeat_delay,
        repeat_rate, state.prev_virtual_dpad_left_down, state.virtual_dpad_left_next_repeat_time);
    const VirtualButtonRepeatResult virtual_nav_right = ProcessVirtualPadButtonRepeat(
        frame.virtual_buttons, frame.prev_virtual_buttons, kMaskRight, now, repeat_delay,
        repeat_rate, state.prev_virtual_dpad_right_down, state.virtual_dpad_right_next_repeat_time);
    const VirtualButtonRepeatResult virtual_nav_up = ProcessVirtualPadButtonRepeat(
        frame.virtual_buttons, frame.prev_virtual_buttons, kMaskUp, now, repeat_delay, repeat_rate,
        state.prev_virtual_dpad_up_down, state.virtual_dpad_up_next_repeat_time);
    const VirtualButtonRepeatResult virtual_nav_down = ProcessVirtualPadButtonRepeat(
        frame.virtual_buttons, frame.prev_virtual_buttons, kMaskDown, now, repeat_delay,
        repeat_rate, state.prev_virtual_dpad_down_down, state.virtual_dpad_down_next_repeat_time);

    frame.virtual_lstick_dirs.left = virtual_pad.left_stick.x <= -kNavAxisThreshold;
    frame.virtual_lstick_dirs.right = virtual_pad.left_stick.x >= kNavAxisThreshold;
    frame.virtual_lstick_dirs.up = virtual_pad.left_stick.y <= -kNavAxisThreshold;
    frame.virtual_lstick_dirs.down = virtual_pad.left_stick.y >= kNavAxisThreshold;
    const bool prev_virtual_lstick_left_down =
        first_render ? frame.virtual_lstick_dirs.left : state.prev_virtual_lstick_left_down;
    const bool prev_virtual_lstick_right_down =
        first_render ? frame.virtual_lstick_dirs.right : state.prev_virtual_lstick_right_down;
    const bool prev_virtual_lstick_up_down =
        first_render ? frame.virtual_lstick_dirs.up : state.prev_virtual_lstick_up_down;
    const bool prev_virtual_lstick_down_down =
        first_render ? frame.virtual_lstick_dirs.down : state.prev_virtual_lstick_down_down;

    const bool virtual_lstick_left_edge =
        frame.virtual_lstick_dirs.left && !prev_virtual_lstick_left_down;
    const bool virtual_lstick_right_edge =
        frame.virtual_lstick_dirs.right && !prev_virtual_lstick_right_down;
    const bool virtual_lstick_up_edge =
        frame.virtual_lstick_dirs.up && !prev_virtual_lstick_up_down;
    const bool virtual_lstick_down_edge =
        frame.virtual_lstick_dirs.down && !prev_virtual_lstick_down_down;

    const bool raw_virtual_control_input =
        virtual_pressed(kMaskLeft) || virtual_pressed(kMaskRight) || virtual_pressed(kMaskUp) ||
        virtual_pressed(kMaskDown) || virtual_lstick_left_edge || virtual_lstick_right_edge ||
        virtual_lstick_up_edge || virtual_lstick_down_edge || virtual_pressed(kMaskCross) ||
        virtual_pressed(kMaskTriangle) || virtual_pressed(kMaskSquare) ||
        virtual_pressed(kMaskCircle) || virtual_pressed(kMaskL1) || virtual_pressed(kMaskR1) ||
        virtual_pressed(kMaskL2) || virtual_pressed(kMaskR2) || virtual_pressed(kMaskL3) ||
        virtual_pressed(kMaskR3);
    frame.raw_osk_control_input = raw_virtual_control_input;

    float stick_strength = 0.0f;
    const StickNavDirection stick_dir = ResolveStickNavDirection(
        virtual_pad.left_stick.x, virtual_pad.left_stick.y, &stick_strength);
    const bool stick_dir_edge_pressed =
        IsStickDirectionEdgePressed(stick_dir, virtual_lstick_left_edge, virtual_lstick_right_edge,
                                    virtual_lstick_up_edge, virtual_lstick_down_edge);

    StickNavPulseState stick_nav_state{state.left_stick_repeat_dir,
                                       state.left_stick_next_repeat_time};
    const StickNavPulseResult stick_nav_pulse =
        ProcessStickNavPulse(allow_osk_shortcuts, stick_dir, stick_strength, stick_dir_edge_pressed,
                             stick_nav_state, now);
    state.left_stick_repeat_dir = stick_nav_state.repeat_dir;
    state.left_stick_next_repeat_time = stick_nav_state.next_repeat_time;

    frame.virtual_nav_left = virtual_nav_left.pressed;
    frame.virtual_nav_right = virtual_nav_right.pressed;
    frame.virtual_nav_up = virtual_nav_up.pressed;
    frame.virtual_nav_down = virtual_nav_down.pressed;
    frame.virtual_nav_left_repeat = virtual_nav_left.repeat;
    frame.virtual_nav_right_repeat = virtual_nav_right.repeat;
    frame.virtual_nav_up_repeat = virtual_nav_up.repeat;
    frame.virtual_nav_down_repeat = virtual_nav_down.repeat;
    frame.stick_nav_left = stick_nav_pulse.left;
    frame.stick_nav_right = stick_nav_pulse.right;
    frame.stick_nav_up = stick_nav_pulse.up;
    frame.stick_nav_down = stick_nav_pulse.down;
    frame.stick_nav_left_repeat = stick_nav_pulse.left_repeat;
    frame.stick_nav_right_repeat = stick_nav_pulse.right_repeat;
    frame.stick_nav_up_repeat = stick_nav_pulse.up_repeat;
    frame.stick_nav_down_repeat = stick_nav_pulse.down_repeat;

    frame.nav_left = allow_osk_shortcuts && (frame.virtual_nav_left || frame.stick_nav_left);
    frame.nav_right = allow_osk_shortcuts && (frame.virtual_nav_right || frame.stick_nav_right);
    frame.nav_up = allow_osk_shortcuts && (frame.virtual_nav_up || frame.stick_nav_up);
    frame.nav_down = allow_osk_shortcuts && (frame.virtual_nav_down || frame.stick_nav_down);
    frame.nav_left_repeat =
        allow_osk_shortcuts && (frame.virtual_nav_left_repeat || frame.stick_nav_left_repeat);
    frame.nav_right_repeat =
        allow_osk_shortcuts && (frame.virtual_nav_right_repeat || frame.stick_nav_right_repeat);
    frame.nav_up_repeat =
        allow_osk_shortcuts && (frame.virtual_nav_up_repeat || frame.stick_nav_up_repeat);
    frame.nav_down_repeat =
        allow_osk_shortcuts && (frame.virtual_nav_down_repeat || frame.stick_nav_down_repeat);

    frame.virtual_control_input =
        allow_osk_shortcuts &&
        (virtual_nav_left.pressed || virtual_nav_right.pressed || virtual_nav_up.pressed ||
         virtual_nav_down.pressed || stick_nav_pulse.left || stick_nav_pulse.right ||
         stick_nav_pulse.up || stick_nav_pulse.down || virtual_pressed(kMaskCross) ||
         virtual_pressed(kMaskTriangle) || virtual_pressed(kMaskSquare) ||
         virtual_pressed(kMaskCircle) || virtual_pressed(kMaskL1) || virtual_pressed(kMaskR1) ||
         virtual_pressed(kMaskL2) || virtual_pressed(kMaskR2) || virtual_pressed(kMaskL3) ||
         virtual_pressed(kMaskR3));

    frame.osk_control_input =
        frame.virtual_control_input || (allow_osk_shortcuts && (frame.panel_activate_pressed_raw ||
                                                                frame.panel_activate_repeat_raw));
    return frame;
}

bool ShouldEnterImeTopPanel(const ImeKbLayoutModel& keyboard, int row, int col,
                            const OskPadInputFrame& input, ImeEdgeWrapNavState& wrap_state,
                            double now) {
    if (input.nav_up && DoesImeKeyboardNavigationWrap(keyboard, row, col, -1, 0)) {
        return true;
    }
    return input.nav_down && DoesImeKeyboardNavigationWrap(keyboard, row, col, 1, 0) &&
           !ShouldDelayImeEdgeWrap(wrap_state, 1, 0, input.nav_down_repeat, true, now,
                                   kPanelEdgeWrapHoldDelaySec);
}

void CommitOskPadInputFrame(const OskPadInputFrame& frame, OskPadInputState& state) {
    state.prev_virtual_buttons = frame.virtual_buttons;
    state.prev_virtual_lstick_left_down = frame.virtual_lstick_dirs.left;
    state.prev_virtual_lstick_right_down = frame.virtual_lstick_dirs.right;
    state.prev_virtual_lstick_up_down = frame.virtual_lstick_dirs.up;
    state.prev_virtual_lstick_down_down = frame.virtual_lstick_dirs.down;
}

void DisarmMenuActivate(bool& menu_activate_armed) {
    menu_activate_armed = false;
}

void RearmMenuActivateOnRelease(bool activate_down, bool& menu_activate_armed) {
    if (!menu_activate_armed && !activate_down) {
        menu_activate_armed = true;
    }
}

bool ConsumeMenuActivatePress(bool panel_activate_pressed, bool opened_menu_this_frame,
                              bool& menu_activate_armed) {
    if (!menu_activate_armed || opened_menu_this_frame || !panel_activate_pressed) {
        return false;
    }
    menu_activate_armed = false;
    return true;
}

} // namespace Libraries::Ime
