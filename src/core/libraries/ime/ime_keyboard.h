// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <memory>
#include <mutex>
#include <optional>
#include <string>

#include "core/libraries/ime/ime_common.h"
#include "core/libraries/ime/ime_kb_language.h"

union SDL_Event;

namespace Libraries::Ime {

struct RtcImports;
struct ImeKeyboardEventLink;
using ImeKeyboardLink = std::shared_ptr<ImeKeyboardEventLink>;

struct ImeKeyboardContext {
    ImeKbVariant variant;
    u32 mode;
    u64 generation = 0;
    bool operator==(const ImeKeyboardContext&) const = default;
};

struct ImeKeyboardEventContext {
    std::optional<ImeKeyboardContext> mode;
    ImeKeyboardLink link;
    u64 generation;
};

struct ImeKeyboardText {
    std::string text;
    std::optional<ImeKeyboardContext> context;
    ImeKeyboardLink link;
};

void DiscardImeKeyboardContexts();
bool TrackImeKeyboardEvents(const SDL_Event* event, u32 first, u32 last);
std::optional<ImeKeyboardEventContext> TakeImeKeyboardEventContext(u32 event_id);

enum class ImeKbKeyAction : u8;
ImeKeyboardLink QueueImeOskKey(ImeKbKeyAction action, const char* text, ImeKbVariant variant,
                               bool uppercase, bool repeat = false, bool shortcut = false);
void InitializeImeKeyboard();
std::optional<ImeKeyboardContext> GetImeExternalKeyboardContext(bool settled_only = false);
bool IsCurrentImeKeyboardInput(u64 generation);
void SetImeKeyboardCompositionState(bool preedit, bool selected);
bool ProcessImeKeyboardEvent(SDL_Event& event);
bool IsImeKeyboardActive();
bool TakeImeKeyboardOverflow();
void ConfigureImeKeyboard(bool active, s32 user_id = -1,
                          const OrbisImeParamExtended* extended = nullptr,
                          OrbisImeOption options = OrbisImeOption::DEFAULT,
                          OrbisImeEventHandler handler = nullptr,
                          u64 application_deactivations = 0);
bool HasImeKeyboardHandler(OrbisImeEventHandler handler);
Error DispatchImeKeyboard(OrbisImeEventHandler handler, const RtcImports* rtc,
                          std::unique_lock<std::recursive_mutex>& api_lock, bool combined = false);
bool IsImeKeyboardEventPending(const ImeKeyboardLink& link);
ImeKeyboardLink RecordImeKeyboardEvent(const ImeKeyboardLink& link, char16_t input_character);
void DispatchQueuedImeKeyboard(OrbisImeEventHandler handler,
                               std::unique_lock<std::recursive_mutex>& api_lock,
                               const ImeKeyboardLink& before = {});
void DispatchPairedImeKeyboard(const ImeKeyboardLink& link,
                               std::unique_lock<std::recursive_mutex>& api_lock);

} // namespace Libraries::Ime
