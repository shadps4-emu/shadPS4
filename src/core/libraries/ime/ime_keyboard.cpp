// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <array>
#include <atomic>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <utility>
#include <vector>
#include <SDL3/SDL_keyboard.h>
#include <SDL3/SDL_timer.h>
#include <imgui_internal.h>
#include "common/scope_exit.h"
#include "core/emulator_settings.h"
#include "core/libraries/ime/ime.h"
#include "core/libraries/ime/ime_composition.h"
#include "core/libraries/ime/ime_imports.h"
#include "core/libraries/ime/ime_kb_layout.h"
#include "core/libraries/ime/ime_keyboard.h"
#include "core/libraries/system/systemservice.h"
#include "core/user_settings.h"
#include "input/input_handler.h"

namespace Libraries::Ime {

extern const RtcImports* g_rtc;

struct alignas(4) ImeKeyboardUse {
    enum class Kind : u16 {
        Pending,
        Operation,
        DirectText,
    };

    Kind kind = Kind::Pending;
    char16_t character = 0;
};

struct ImeKeyboardEventLink {
    u64 ime_generation;
    u64 keyboard_generation;
    bool pair_callbacks;
    std::shared_ptr<std::atomic<ImeKeyboardUse>> use;
    bool submitted = false;
    bool queued = false;
};

namespace {

struct KeyboardClient;
using KeyboardResourceIds =
    std::array<u32, std::size(OrbisImeKeyboardResourceIdArray{}.resource_id)>;
constexpr u32 OskResourceId = 1;
constexpr s32 EveryoneUserId = 0xfe;
constexpr std::size_t MaxKeyboardEvents = 4096;
constexpr std::size_t MaxKeyboardsPerUser = 3;
constexpr std::size_t MaxDisconnectedKeyboards = 16;
constexpr u32 KeyboardRepeatDelayMs = 500;
constexpr u32 KeyboardRepeatIntervalMs = 30;
constexpr u64 KeyboardRepeatDelayNs = SDL_MS_TO_NS(KeyboardRepeatDelayMs);
constexpr u64 KeyboardRepeatIntervalNs = SDL_MS_TO_NS(KeyboardRepeatIntervalMs);

struct KeyboardInput {
    SDL_Event event{};
    std::string text;
    u64 generation = 0;
    SDL_Keycode character = 0;
    bool route_to_ime = false;
    bool synthesize_text = false;
    bool normalize_text = false;
    bool method_key = false;
    u32 resource_id = 0;
    s32 user_id = -1;
    s32 assigned_user = -1;
    ImeKbVariant variant = ImeKbVariant::Automatic;
    std::optional<u32> external_mode;
    std::optional<OrbisImeKeycode> osk_code;
    std::weak_ptr<KeyboardClient> client;
    ImeKeyboardLink link;
    OrbisImeKeyboardResourceIdArray resources{};
};

struct RepeatingKey {
    SDL_KeyboardEvent event;
    u32 resource_id;
    s32 user_id;
    u64 next_repeat;
};

struct KeyboardOutputState {
    u32 mode = 0;
    bool shift_pending = false;
    bool caps_locked = false;
    char16_t previous_character = 0;

    void SetMode(u32 new_mode) {
        mode = new_mode;
        shift_pending = false;
        previous_character = 0;
    }
};

struct KeyboardEvent {
    OrbisImeEvent event;
    std::weak_ptr<ImeKeyboardEventLink> link;
    std::shared_ptr<std::atomic<ImeKeyboardUse>> use;
    bool can_pair;
};

struct KeyboardClient {
    s32 user_id;
    OrbisImeKeyboardParam param;
    u32 default_mode = 0;
    bool initial_caps_locked = false;
    std::map<s32, KeyboardOutputState> output_states;
    std::deque<KeyboardEvent> events;
    std::atomic<bool> event_overflow = false;
    std::vector<RepeatingKey> repeating_keys;
    SDL_Keymod repeat_modifiers = SDL_KMOD_NONE;
    u64 opening_deactivations = 0;
    bool abort_reported = false;

    bool IsAborted(const SystemService::ApplicationActivity& activity) const {
        return activity.deactivations != opening_deactivations &&
               True(param.option & OrbisImeKeyboardOption::DisableResume);
    }

    bool ReceivesKeycodes(bool ime_active) const {
        return !ime_active || True(param.option & OrbisImeKeyboardOption::EffectiveWithIme);
    }

    bool ReceivesUser(s32 user) const {
        return user_id == EveryoneUserId || user_id == user;
    }

    KeyboardOutputState& OutputFor(s32 user) {
        return output_states
            .try_emplace(
                user, KeyboardOutputState{.mode = default_mode, .caps_locked = initial_caps_locked})
            .first->second;
    }

    bool RepeatsEachKey() const {
        constexpr auto options =
            OrbisImeKeyboardOption::Repeat | OrbisImeKeyboardOption::RepeatEachKey;
        return (param.option & options) == options;
    }

    void QueueEvent(const OrbisImeEvent& event, const ImeKeyboardLink& link = {},
                    bool last_keycode = true) {
        if (events.size() >= MaxKeyboardEvents) {
            event_overflow = true;
            return;
        }
        const bool can_pair = link && link->pair_callbacks && last_keycode;
        events.push_back({event, link, link ? link->use : nullptr, can_pair});
        if (can_pair) {
            link->queued = true;
        }
    }
};

struct PhysicalKeyboard {
    SDL_KeyboardID device;
    u32 resource_id;
    int slot;
    s32 assigned_user;

    s32 UserId(s32 default_user) const {
        return assigned_user >= 0 ? assigned_user : default_user;
    }
};

struct KeyboardResource {
    u32 id = 0;
    s32 user_id = -1;
};

using KeyboardRoster = std::array<KeyboardResource, std::tuple_size_v<KeyboardResourceIds>>;

struct KeyboardTextSource {
    SDL_WindowID window_id;
    u32 resource_id;
    s32 assigned_user;
    SDL_Scancode scancode;
    std::weak_ptr<ImeKeyboardEventLink> link;
};

struct ImeCapsText {
    SDL_WindowID window_id;
    SDL_Keycode original;
    SDL_Keycode replacement;
};

std::shared_ptr<KeyboardClient> keyboard_client;
std::mutex input_mutex;
std::deque<KeyboardInput> keyboard_input;
std::deque<KeyboardInput> filtered_input;
std::vector<PhysicalKeyboard> keyboard_resources;
std::optional<KeyboardTextSource> keyboard_text_source;
std::deque<std::pair<u32, OrbisImeKeyboardInfo>> disconnected_keyboards;
u32 next_keyboard_resource_id = OskResourceId + 1;
OrbisImeKeyboardType osk_keyboard_type{};
std::atomic<bool> ime_active = false;
std::optional<u64> ime_resume_limit;
u64 observed_deactivations = 0;
s32 ime_user_id = -1;
OrbisImeEventHandler ime_event_handler = nullptr;
OrbisImeParamExtended ime_extended{};
ImeKbVariant ime_variant = ImeKbVariant::Automatic;
char16_t ime_dead_key = 0;
std::array<SDL_Scancode, 11> ime_keypad_keys{};
u32 ime_method_state = 0;
bool ime_shift_pending = false;
bool ime_eisuu_enables_caps = false;
bool ime_eisuu_mode_active = false;
bool ime_caps_locked = false;
std::optional<ImeCapsText> ime_caps_text;
u64 ime_generation = 0;
u64 keyboard_generation = 0;
bool ime_keyboard_overflow = false;
bool dispatching = false;
bool discard_filtered_text = false;
std::map<u32, ImeKeyboardEventContext> keyboard_event_contexts;
thread_local const SDL_Event* context_event = nullptr;
thread_local std::optional<ImeKeyboardEventContext> event_context;

void ResetKeyboardInputState() {
    ime_caps_text.reset();
    keyboard_text_source.reset();
    if (keyboard_client) {
        keyboard_client->repeating_keys.clear();
        keyboard_client->repeat_modifiers = SDL_KMOD_NONE;
    }
}

SystemService::ApplicationActivity SynchronizeKeyboardActivity() {
    const auto activity = SystemService::GetApplicationActivity();
    if (observed_deactivations != activity.deactivations) {
        observed_deactivations = activity.deactivations;
        ResetKeyboardInputState();
    }
    return activity;
}

bool RawImeAcceptsKeyboard(const SystemService::ApplicationActivity& activity) {
    return ime_active && (!ime_resume_limit || *ime_resume_limit == activity.deactivations);
}

ImeKeyboardLink MakeImeKeyboardLink(const KeyboardClient& client, bool external_keyboard) {
    const bool pair_callbacks =
        ime_user_id == client.user_id && ime_event_handler == client.param.handler;
    if (!pair_callbacks && !external_keyboard) {
        return {};
    }
    auto use = external_keyboard ? std::make_shared<std::atomic<ImeKeyboardUse>>() : nullptr;
    return std::make_shared<ImeKeyboardEventLink>(ime_generation, keyboard_generation,
                                                  pair_callbacks, std::move(use));
}

bool IsCurrentKeyboardLink(const ImeKeyboardLink& link) {
    return link && keyboard_client && link->keyboard_generation == keyboard_generation &&
           link->ime_generation == ime_generation &&
           !keyboard_client->IsAborted(SystemService::GetApplicationActivity());
}

void SendKeyboardEvent(KeyboardClient& client, std::unique_lock<std::recursive_mutex>& api_lock,
                       bool paired = false) {
    auto queued = std::move(client.events.front());
    client.events.pop_front();
    if (queued.can_pair) {
        if (const auto link = queued.link.lock()) {
            link->queued = false;
        }
    }
    if (queued.use) {
        const auto use = queued.use->load();
        if (use.kind != ImeKeyboardUse::Kind::Pending) {
            auto& key = queued.event.param.keycode;
            const bool direct_text =
                use.kind == ImeKeyboardUse::Kind::DirectText && key.character == use.character &&
                (key.status & static_cast<u32>(OrbisImeKeycodeState::CHARACTER_VALID));
            const auto source = direct_text ? OrbisImeKeycodeState::FROM_IME_INPUT
                                            : OrbisImeKeycodeState::FROM_IME_OPERATION;
            key.status |= static_cast<u32>(source);
        }
    }
    if (paired) {
        queued.event.param.keycode.status |= static_cast<u32>(OrbisImeKeycodeState::WITH_IME);
    }
    api_lock.unlock();
    client.param.handler(client.param.arg, &queued.event);
    api_lock.lock();
}

void DrainKeyboardEvents(const std::shared_ptr<KeyboardClient>& client,
                         OrbisImeEventHandler handler,
                         std::unique_lock<std::recursive_mutex>& api_lock, bool combined,
                         const ImeKeyboardLink& before = {}) {
    while (client && keyboard_client == client && client->param.handler == handler &&
           !client->events.empty()) {
        const auto& queued = client->events.front();
        const auto activity = SystemService::GetApplicationActivity();
        if (queued.event.id != OrbisImeEventId::KeyboardAbort &&
            (activity.background || client->IsAborted(activity))) {
            break;
        }
        const auto link = queued.link.lock();
        const bool waiting_for_ime =
            IsCurrentKeyboardLink(link) &&
            ((combined && queued.can_pair) ||
             (queued.use && queued.use->load().kind == ImeKeyboardUse::Kind::Pending));
        if (before ? queued.can_pair && link == before : waiting_for_ime) {
            break;
        }
        SendKeyboardEvent(*client, api_lock);
    }
}

ImeKbVariant KeyboardVariant() {
    const auto profiles = GetImeKeyboardLanguageProfiles();
    const auto language = EmulatorSettings.GetConsoleLanguage();
    const auto profile =
        std::ranges::find(profiles, language, &ImeKbLanguageProfile::console_language);
    return profile == profiles.end() ? ImeKbVariant::English_US : profile->variant;
}

OrbisImeKeyboardType KeyboardType(ImeKbVariant variant) {
    constexpr std::array types{
        OrbisImeKeyboardType::ENGLISH_US,
        OrbisImeKeyboardType::ENGLISH_US,
        OrbisImeKeyboardType::ENGLISH_GB,
        OrbisImeKeyboardType::POLISH,
        OrbisImeKeyboardType::SPANISH,
        OrbisImeKeyboardType::GERMAN,
        OrbisImeKeyboardType::SPANISH_LA,
        OrbisImeKeyboardType::DUTCH,
        OrbisImeKeyboardType::DANISH,
        OrbisImeKeyboardType::RUSSIAN,
        OrbisImeKeyboardType::SWEDISH,
        OrbisImeKeyboardType::FINNISH,
        OrbisImeKeyboardType::FRENCH_CA,
        OrbisImeKeyboardType::FRENCH,
        OrbisImeKeyboardType::ITALIAN,
        OrbisImeKeyboardType::NORWEGIAN,
        OrbisImeKeyboardType::PORTUGUESE_PT,
        OrbisImeKeyboardType::PORTUGUESE_BR,
        OrbisImeKeyboardType::TURKISH,
        OrbisImeKeyboardType::JAPANESE_ROMAN,
        OrbisImeKeyboardType::JAPANESE_KANA,
        OrbisImeKeyboardType::KOREAN,
        OrbisImeKeyboardType::SM_CHINESE,
        OrbisImeKeyboardType::TR_CHINESE_PY_HK,
        OrbisImeKeyboardType::TR_CHINESE_PY_TW,
        OrbisImeKeyboardType::TR_CHINESE_ZY,
        OrbisImeKeyboardType::TR_CHINESE_CG,
        OrbisImeKeyboardType::ARABIC_AR,
        OrbisImeKeyboardType::THAI,
        OrbisImeKeyboardType::CZECH,
        OrbisImeKeyboardType::GREEK,
        OrbisImeKeyboardType::HUNGARIAN,
        OrbisImeKeyboardType::INDONESIAN,
        OrbisImeKeyboardType::ROMANIAN,
        OrbisImeKeyboardType::VIETNAMESE,
        OrbisImeKeyboardType::UKRAINIAN,
    };
    static_assert(types.size() == static_cast<std::size_t>(ImeKbVariant::Ukrainian) + 1);
    const auto index = static_cast<std::size_t>(variant);
    return index < types.size() ? types[index] : OrbisImeKeyboardType::ENGLISH_US;
}

OrbisImeKeyboardType KeyboardType() {
    return KeyboardType(KeyboardVariant());
}

bool ValidUser(s32 user_id) {
    s32 sdk = 0;
    Libkernel()->sceKernelGetCompiledSdkVersion(&sdk);
    if (user_id == EveryoneUserId || (sdk < 0x1500000 && (user_id == -1 || user_id == 0xff))) {
        return true;
    }
    return IsRegisteredImeUser(user_id);
}

s32 KeyboardResourceUser(s32 user_id) {
    if (user_id == EveryoneUserId) {
        if (const auto* user = UserManagement.GetUserByPlayerIndex(1)) {
            return user->user_id;
        }
        return -1;
    }
    return user_id;
}

bool IsOskResourceConnected(const KeyboardClient& client) {
    constexpr auto osk_options =
        OrbisImeKeyboardOption::AddOsk | OrbisImeKeyboardOption::EffectiveWithIme;
    return ime_active && (client.param.option & osk_options) == osk_options &&
           (client.user_id == EveryoneUserId ||
            client.user_id == KeyboardResourceUser(ime_user_id));
}

KeyboardRoster GetKeyboardRoster(const KeyboardClient& client) {
    KeyboardRoster roster{};
    const auto default_user = KeyboardResourceUser(client.user_id);
    const auto osk_user = KeyboardResourceUser(ime_user_id);
    const bool include_osk = IsOskResourceConnected(client);
    const auto physical_limit = roster.size() - include_osk;
    std::size_t count = 0;
    for (const auto& keyboard : keyboard_resources) {
        if (count == physical_limit) {
            break;
        }
        const auto user = keyboard.UserId(default_user);
        const auto limit = MaxKeyboardsPerUser - (include_osk && osk_user == user);
        if (client.ReceivesUser(user) &&
            std::ranges::count(std::span{roster}.first(count), user, &KeyboardResource::user_id) <
                static_cast<std::ptrdiff_t>(limit)) {
            roster[count++] = {keyboard.resource_id, user};
        }
    }
    if (include_osk) {
        roster[count] = {OskResourceId, osk_user};
    }
    return roster;
}

KeyboardResourceIds GetKeyboardResources(const KeyboardRoster& roster, s32 user_id) {
    KeyboardResourceIds resources{};
    std::size_t count = 0;
    for (const auto& entry : roster) {
        if (entry.id == 0) {
            break;
        }
        if (user_id == EveryoneUserId || entry.user_id == user_id) {
            resources[count++] = entry.id;
        }
    }
    return resources;
}

OrbisImeKeyboardInfo KeyboardInfo(s32 user_id, OrbisImeKeyboardDeviceType device,
                                  OrbisImeKeyboardType type, bool connected) {
    OrbisImeKeyboardInfo info{};
    info.user_id = user_id;
    info.device = device;
    info.type = type;
    info.repeat_delay = KeyboardRepeatDelayMs;
    info.repeat_rate = KeyboardRepeatIntervalMs;
    info.status =
        connected ? OrbisImeKeyboardStatus::Connected : OrbisImeKeyboardStatus::Disconnected;
    return info;
}

void RememberDisconnectedKeyboard(u32 resource_id, s32 user_id, OrbisImeKeyboardDeviceType device,
                                  OrbisImeKeyboardType type) {
    std::erase_if(disconnected_keyboards,
                  [resource_id](const auto& entry) { return entry.first == resource_id; });
    if (disconnected_keyboards.size() == MaxDisconnectedKeyboards) {
        disconnected_keyboards.pop_front();
    }
    disconnected_keyboards.emplace_back(resource_id, KeyboardInfo(user_id, device, type, false));
}

void QueueKeyboardTopology(const std::shared_ptr<KeyboardClient>& client, u32 type, s32 user_id,
                           const KeyboardResourceIds& resources) {
    if (keyboard_input.size() >= MaxKeyboardEvents) {
        client->event_overflow = true;
        return;
    }
    KeyboardInput input{};
    input.event.type = type;
    input.client = client;
    input.resources.user_id = user_id;
    std::ranges::copy(resources, input.resources.resource_id);
    keyboard_input.push_back(std::move(input));
}

void QueueKeyboardRosterChanges(const std::shared_ptr<KeyboardClient>& client,
                                const KeyboardRoster& before, u32 transition) {
    if (!client || client->IsAborted(SystemService::GetApplicationActivity())) {
        return;
    }
    const auto after = GetKeyboardRoster(*client);
    std::array<s32, std::tuple_size_v<KeyboardRoster> * 2> users{};
    std::size_t count = 0;
    for (const auto* roster : {&before, &after}) {
        for (const auto& entry : *roster) {
            if (entry.id == 0) {
                break;
            }
            if (std::ranges::contains(std::span{users}.first(count), entry.user_id)) {
                continue;
            }
            users[count++] = entry.user_id;
            const auto previous = GetKeyboardResources(before, entry.user_id);
            const auto current = GetKeyboardResources(after, entry.user_id);
            if (previous == current) {
                continue;
            }
            const bool lost = std::ranges::any_of(previous, [&current](u32 id) {
                return id != 0 && !std::ranges::contains(current, id);
            });
            const bool gained = std::ranges::any_of(current, [&previous](u32 id) {
                return id != 0 && !std::ranges::contains(previous, id);
            });
            const u32 type = lost && gained ? transition
                             : gained       ? SDL_EVENT_KEYBOARD_ADDED
                                            : SDL_EVENT_KEYBOARD_REMOVED;
            QueueKeyboardTopology(client, type, entry.user_id, current);
        }
    }
}

void QueueKeyboardRepeats(const std::shared_ptr<KeyboardClient>& client, u64 now,
                          std::size_t reserved_slots = 0) {
    auto& keys = client->repeating_keys;
    while (!keys.empty()) {
        const auto key = std::ranges::min_element(keys, {}, &RepeatingKey::next_repeat);
        if (key->next_repeat > now) {
            return;
        }
        if (keyboard_input.size() >= MaxKeyboardEvents - reserved_slots) {
            client->event_overflow = true;
            for (auto& pending : keys) {
                if (pending.next_repeat <= now) {
                    const auto elapsed = now - pending.next_repeat;
                    pending.next_repeat =
                        now + KeyboardRepeatIntervalNs - elapsed % KeyboardRepeatIntervalNs;
                }
            }
            return;
        }
        KeyboardInput input{};
        input.event.key = key->event;
        input.event.key.timestamp = key->next_repeat;
        input.event.key.repeat = true;
        input.event.key.mod = client->repeat_modifiers;
        input.event.key.key =
            SDL_GetKeyFromScancode(key->event.scancode, client->repeat_modifiers, true);
        input.character =
            SDL_GetKeyFromScancode(key->event.scancode, client->repeat_modifiers, false);
        input.generation = ime_generation;
        input.resource_id = key->resource_id;
        input.user_id = key->user_id;
        input.client = client;
        keyboard_input.push_back(std::move(input));
        key->next_repeat += KeyboardRepeatIntervalNs;
    }
}

void UpdateKeyboardRepeat(KeyboardClient& client, const SDL_KeyboardEvent& event, u32 resource_id,
                          s32 user_id, bool admitted, u64 now) {
    client.repeat_modifiers = event.mod;
    const auto scancode = event.scancode;
    if (event.repeat || scancode <= SDL_SCANCODE_UNKNOWN || scancode >= SDL_SCANCODE_COUNT ||
        (scancode >= SDL_SCANCODE_LCTRL && scancode <= SDL_SCANCODE_RGUI) ||
        scancode == SDL_SCANCODE_CAPSLOCK || scancode == SDL_SCANCODE_NUMLOCKCLEAR ||
        scancode == SDL_SCANCODE_SCROLLLOCK) {
        return;
    }
    auto& keys = client.repeating_keys;
    const auto existing =
        std::ranges::find_if(keys, [scancode, resource_id](const RepeatingKey& key) {
            return key.resource_id == resource_id && key.event.scancode == scancode;
        });
    if (event.type == SDL_EVENT_KEY_UP) {
        if (existing != keys.end()) {
            keys.erase(existing);
        }
    } else if (admitted && existing == keys.end()) {
        keys.push_back({event, resource_id, user_id, now + KeyboardRepeatDelayNs});
    }
}

const PhysicalKeyboard* FindPhysicalKeyboard(SDL_KeyboardID device) {
    if (device == 0 && !keyboard_resources.empty()) {
        return &*std::ranges::min_element(keyboard_resources, {}, &PhysicalKeyboard::slot);
    }
    const auto found = std::ranges::find(keyboard_resources, device, &PhysicalKeyboard::device);
    return found == keyboard_resources.end() ? nullptr : &*found;
}

const PhysicalKeyboard& GetPhysicalKeyboardResource(SDL_KeyboardID device) {
    if (const auto* found = FindPhysicalKeyboard(device)) {
        return *found;
    }
    int slot = 1;
    while (std::ranges::contains(keyboard_resources, slot, &PhysicalKeyboard::slot)) {
        ++slot;
    }
    const auto users = EmulatorSettings.GetImeKeyboardUsers();
    const auto index = static_cast<std::size_t>(slot - 1);
    const auto user = index < users.size() ? users[index] : -1;
    return keyboard_resources.emplace_back(device, next_keyboard_resource_id++, slot,
                                           IsRegisteredImeUser(user) ? user : -1);
}

void DisconnectPhysicalKeyboard(SDL_KeyboardID device, s32 default_user) {
    const auto found = std::ranges::find(keyboard_resources, device, &PhysicalKeyboard::device);
    if (found != keyboard_resources.end()) {
        const auto id = found->resource_id;
        const auto user = found->UserId(default_user);
        if (keyboard_client) {
            std::erase_if(keyboard_client->repeating_keys,
                          [id](const RepeatingKey& key) { return key.resource_id == id; });
        }
        if (keyboard_text_source && keyboard_text_source->resource_id == id) {
            keyboard_text_source.reset();
        }
        RememberDisconnectedKeyboard(id, user, OrbisImeKeyboardDeviceType::Keyboard,
                                     KeyboardType());
        keyboard_resources.erase(found);
    }
}

u32 KeyStatus(SDL_Keymod modifiers) {
    u32 status = static_cast<u32>(OrbisImeKeycodeState::KEYCODE_VALID);
    constexpr std::array<SDL_Keymod, 11> masks = {SDL_KMOD_LCTRL, SDL_KMOD_LSHIFT, SDL_KMOD_LALT,
                                                  SDL_KMOD_LGUI,  SDL_KMOD_RCTRL,  SDL_KMOD_RSHIFT,
                                                  SDL_KMOD_RALT,  SDL_KMOD_RGUI,   SDL_KMOD_NUM,
                                                  SDL_KMOD_CAPS,  SDL_KMOD_SCROLL};
    for (u32 i = 0; i < masks.size(); ++i) {
        if ((modifiers & masks[i]) != 0) {
            status |= 1U << (8 + i);
        }
    }
    return status;
}

SDL_Keymod KeyModifiers(u32 status) {
    constexpr std::array<SDL_Keymod, 11> masks = {SDL_KMOD_LCTRL, SDL_KMOD_LSHIFT, SDL_KMOD_LALT,
                                                  SDL_KMOD_LGUI,  SDL_KMOD_RCTRL,  SDL_KMOD_RSHIFT,
                                                  SDL_KMOD_RALT,  SDL_KMOD_RGUI,   SDL_KMOD_NUM,
                                                  SDL_KMOD_CAPS,  SDL_KMOD_SCROLL};
    SDL_Keymod modifiers = SDL_KMOD_NONE;
    for (u32 i = 0; i < masks.size(); ++i) {
        if ((status & (1U << (8 + i))) != 0) {
            modifiers |= masks[i];
        }
    }
    return modifiers;
}

bool IsJapaneseKeyboard(ImeKbVariant variant) {
    return variant == ImeKbVariant::Japanese || variant == ImeKbVariant::Japanese_Gojuon;
}

bool IsJapaneseAlphanumericKey(ImeKbVariant variant, SDL_Scancode key) {
    if (!IsJapaneseKeyboard(variant)) {
        return false;
    }
#ifdef SDL_PLATFORM_MACOS
    return key == SDL_SCANCODE_LANG2;
#else
    return key == SDL_SCANCODE_LANG2 || key == SDL_SCANCODE_CAPSLOCK;
#endif
}

void UpdateCapsLock(bool& locked, const SDL_KeyboardEvent& key, bool enable_without_shift,
                    bool switching_to_alphanumeric) {
    if (key.type != SDL_EVENT_KEY_DOWN || key.repeat) {
        return;
    }
    if (switching_to_alphanumeric && enable_without_shift) {
        locked = true;
    } else if (locked || enable_without_shift || (key.mod & SDL_KMOD_SHIFT)) {
        locked = !locked;
    }
}

SDL_Keymod ApplyCapsLock(SDL_Keymod modifiers, bool locked) {
    return locked ? modifiers | SDL_KMOD_CAPS : modifiers & ~SDL_KMOD_CAPS;
}

void ApplyRawImeCapsLock(SDL_KeyboardEvent& key) {
    const bool eisuu = IsJapaneseAlphanumericKey(ime_variant, key.scancode);
    if (eisuu || key.scancode == SDL_SCANCODE_CAPSLOCK) {
        UpdateCapsLock(ime_caps_locked, key, !eisuu || ime_eisuu_enables_caps,
                       eisuu && (ime_method_state & 0x04000000U));
    }
    key.mod = ApplyCapsLock(key.mod, ime_caps_locked);
}

void ApplyRawImeCapsText(SDL_Event& event) {
    const auto pending = std::exchange(ime_caps_text, std::nullopt);
    if (!pending || event.text.windowID != pending->window_id || !event.text.text) {
        return;
    }
    unsigned int character = 0;
    const auto bytes = ImTextCharFromUtf8(&character, event.text.text, nullptr);
    if (character == pending->original && event.text.text[bytes] == '\0') {
        static thread_local char replacement[5]{};
        ImTextCharToUtf8(replacement, pending->replacement);
        event.text.text = replacement;
    }
}

bool UpdateKeyboardMethod(ImeKbVariant variant, const SDL_KeyboardEvent& event, u32& mode,
                          bool& shift_pending) {
    if (event.repeat || ResolveImeExternalKeyboardMode(variant, ~0U) == 0) {
        return false;
    }
    const auto key = event.scancode;
    const bool shift_key = key == SDL_SCANCODE_LSHIFT || key == SDL_SCANCODE_RSHIFT;
    const bool alt_key = key == SDL_SCANCODE_LALT || key == SDL_SCANCODE_RALT;
    const bool chinese_shift =
        variant == ImeKbVariant::Chinese_TW_Zhuyin || variant == ImeKbVariant::Chinese_TW_Cangjie;
    if (event.type == SDL_EVENT_KEY_UP) {
        if (shift_key && std::exchange(shift_pending, false) && chinese_shift) {
            mode ^= 0x04000000U;
            return true;
        }
        return false;
    }
    if (shift_key) {
        shift_pending = true;
    } else {
        shift_pending = false;
    }
    const bool chord =
        (shift_key && (event.mod & SDL_KMOD_ALT)) || (alt_key && (event.mod & SDL_KMOD_SHIFT));
    const bool arabic_chord = (key == SDL_SCANCODE_LSHIFT && (event.mod & SDL_KMOD_LALT)) ||
                              (key == SDL_SCANCODE_LALT && (event.mod & SDL_KMOD_LSHIFT));
    if ((variant == ImeKbVariant::Arabic ? arabic_chord : chord) ||
        (variant == ImeKbVariant::Korean &&
         (key == SDL_SCANCODE_RALT || key == SDL_SCANCODE_LANG1)) ||
        (IsJapaneseKeyboard(variant) && (key == SDL_SCANCODE_LANG5 || key == SDL_SCANCODE_GRAVE))) {
        mode ^= 0x04000000U;
        shift_pending = false;
        return true;
    }
    if (IsJapaneseKeyboard(variant)) {
        if (IsJapaneseAlphanumericKey(variant, key)) {
            mode &= ~0x0c000000U;
            return true;
        }
        if (key == SDL_SCANCODE_INTERNATIONAL2 || key == SDL_SCANCODE_LANG3 ||
            key == SDL_SCANCODE_LANG4) {
            const bool katakana =
                key == SDL_SCANCODE_LANG3 ||
                (key == SDL_SCANCODE_INTERNATIONAL2 && (event.mod & SDL_KMOD_SHIFT));
            mode = (mode & ~0x0c000000U) | 0x04000000U | (katakana ? 0x08000000U : 0U);
            return true;
        }
        if ((mode & 0x03000000U) && key >= SDL_SCANCODE_F6 && key <= SDL_SCANCODE_F10) {
            constexpr std::array<u32, 5> modes{0x14000000U, 0x1c000000U, 0x0c000000U, 0x18000000U,
                                               0x08000000U};
            mode = (mode & ~0x1c000000U) | modes[key - SDL_SCANCODE_F6];
            return true;
        }
    }
    return false;
}

SDL_Scancode ImeKeypadNavigationKey(SDL_Scancode key, SDL_Keymod modifiers) {
    if (modifiers & SDL_KMOD_NUM) {
        return key;
    }
    if (key >= SDL_SCANCODE_KP_1 && key <= SDL_SCANCODE_KP_PERIOD) {
        constexpr std::array navigation{
            SDL_SCANCODE_END,    SDL_SCANCODE_DOWN,   SDL_SCANCODE_PAGEDOWN, SDL_SCANCODE_LEFT,
            SDL_SCANCODE_CLEAR,  SDL_SCANCODE_RIGHT,  SDL_SCANCODE_HOME,     SDL_SCANCODE_UP,
            SDL_SCANCODE_PAGEUP, SDL_SCANCODE_INSERT, SDL_SCANCODE_DELETE};
        return navigation[key - SDL_SCANCODE_KP_1];
    }
    return key;
}

void NormalizeImeKeypadEvent(SDL_KeyboardEvent& event) {
    const auto physical_key = event.scancode;
    if (physical_key < SDL_SCANCODE_KP_1 || physical_key > SDL_SCANCODE_KP_PERIOD) {
        return;
    }
    auto& held_key = ime_keypad_keys[physical_key - SDL_SCANCODE_KP_1];
    const auto key = held_key != SDL_SCANCODE_UNKNOWN
                         ? held_key
                         : ImeKeypadNavigationKey(physical_key, event.mod);
    held_key = event.type == SDL_EVENT_KEY_UP ? SDL_SCANCODE_UNKNOWN : key;
    event.scancode = key;
    event.key = SDL_GetKeyFromScancode(key, event.mod, true);
}

char16_t ImeAlphabetKey(SDL_Scancode key, SDL_Keymod modifiers,
                        const OrbisImeParamExtended& extended, ImeKbVariant variant) {
    if (variant == ImeKbVariant::Arabic && (extended.ext_keyboard_mode & 2U) &&
        (modifiers & SDL_KMOD_RCTRL) && (modifiers & SDL_KMOD_RSHIFT) && key >= SDL_SCANCODE_1 &&
        key <= SDL_SCANCODE_4) {
        return std::u16string_view(u"\u200d\u200c\u200e\u200f")[key - SDL_SCANCODE_1];
    }
    if (modifiers & (SDL_KMOD_CTRL | SDL_KMOD_ALT | SDL_KMOD_GUI)) {
        return 0;
    }
    if (ImeKeypadNavigationKey(key, modifiers) != key) {
        return 0;
    }
    const bool shift = (modifiers & SDL_KMOD_SHIFT) != 0;
    if (key >= SDL_SCANCODE_A && key <= SDL_SCANCODE_Z) {
        const bool uppercase = shift != ((modifiers & SDL_KMOD_CAPS) != 0);
        return (uppercase ? u'A' : u'a') + key - SDL_SCANCODE_A;
    }
    if (key >= SDL_SCANCODE_1 && key <= SDL_SCANCODE_0) {
        return (shift ? std::u16string_view(u"!@#$%^&*()")
                      : std::u16string_view(u"1234567890"))[key - SDL_SCANCODE_1];
    }
    if (key >= SDL_SCANCODE_KP_1 && key <= SDL_SCANCODE_KP_9) {
        return u'1' + key - SDL_SCANCODE_KP_1;
    }
    if (key == SDL_SCANCODE_KP_0) {
        return u'0';
    }
    constexpr std::array keypad_symbols{SDL_SCANCODE_KP_DIVIDE, SDL_SCANCODE_KP_MULTIPLY,
                                        SDL_SCANCODE_KP_MINUS,  SDL_SCANCODE_KP_PLUS,
                                        SDL_SCANCODE_KP_PERIOD, SDL_SCANCODE_KP_EQUALS,
                                        SDL_SCANCODE_KP_COMMA};
    if (const auto found = std::ranges::find(keypad_symbols, key); found != keypad_symbols.end()) {
        return std::u16string_view(u"/*-+.=,")[found - keypad_symbols.begin()];
    }
    constexpr std::array keys{
        SDL_SCANCODE_SPACE,       SDL_SCANCODE_MINUS,        SDL_SCANCODE_EQUALS,
        SDL_SCANCODE_LEFTBRACKET, SDL_SCANCODE_RIGHTBRACKET, SDL_SCANCODE_BACKSLASH,
        SDL_SCANCODE_SEMICOLON,   SDL_SCANCODE_APOSTROPHE,   SDL_SCANCODE_GRAVE,
        SDL_SCANCODE_COMMA,       SDL_SCANCODE_PERIOD,       SDL_SCANCODE_SLASH};
    const auto found = std::ranges::find(keys, key);
    if (found == keys.end()) {
        return 0;
    }
    return (shift ? std::u16string_view(u" _+{}|:\"~<>?")
                  : std::u16string_view(u" -=[]\\;'`,./"))[found - keys.begin()];
}

std::string ImeExternalKeyText(char16_t character, SDL_Scancode key,
                               const OrbisImeParamExtended& extended, ImeKbVariant variant,
                               char16_t& dead_key) {
    char text[5]{};
    ImTextCharToUtf8(text, character);
    auto mode = extended.ext_keyboard_mode & ~0x10000000U;
    if ((key >= SDL_SCANCODE_KP_DIVIDE && key <= SDL_SCANCODE_KP_PERIOD) ||
        key == SDL_SCANCODE_KP_EQUALS || key == SDL_SCANCODE_KP_COMMA) {
        return ComposeImeExternalText(text, variant, mode, dead_key);
    }
    return ComposeImeExternalText(TransformImeExternalText(text, variant, mode), variant, mode,
                                  dead_key);
}

void QueueKeyboardOutput(KeyboardClient& client, OrbisImeEvent event, SDL_KeyboardEvent key,
                         ImeKbVariant variant, const ImeKeyboardLink& link) {
    auto& code = event.param.keycode;
    auto& output = client.OutputFor(code.user_id);
    const bool shift_required =
        True(client.param.option & OrbisImeKeyboardOption::DisableCapslockWithoutShift);
    if (shift_required || IsJapaneseKeyboard(variant)) {
        const bool eisuu = IsJapaneseAlphanumericKey(variant, key.scancode);
        if (eisuu || key.scancode == SDL_SCANCODE_CAPSLOCK) {
            UpdateCapsLock(output.caps_locked, key, !shift_required, eisuu && (output.mode & 2U));
        }
        const auto modifiers = ApplyCapsLock(key.mod, output.caps_locked);
        if (modifiers != key.mod) {
            code.status ^= static_cast<u32>(OrbisImeKeycodeState::LED_CAPS_LOCK);
            const auto original = SDL_GetKeyFromScancode(key.scancode, key.mod, false);
            const auto replacement = SDL_GetKeyFromScancode(key.scancode, modifiers, false);
            if ((code.status & static_cast<u32>(OrbisImeKeycodeState::CHARACTER_VALID)) &&
                original == code.character && replacement >= 0x20 && replacement <= 0xffff) {
                code.character = static_cast<char16_t>(replacement);
            }
            key.mod = modifiers;
        }
    }
    bool method_key = false;
    if (!(output.mode & 1U)) {
        u32 method =
            ((output.mode & 2U) ? 0x04000000U : 0U) | ((output.mode & 8U) ? 0x08000000U : 0U);
        if (UpdateKeyboardMethod(variant, key, method, output.shift_pending)) {
            method_key = true;
            output.mode = (output.mode & ~2U) | ((method & 0x04000000U) ? 2U : 0U);
            if (variant == ImeKbVariant::Japanese_Gojuon) {
                output.mode = (output.mode & ~8U) | ((method & 0x08000000U) ? 8U : 0U);
            }
            output.previous_character = 0;
        }
    }
    if (event.id == OrbisImeEventId::KeyboardKeycodeUp || method_key) {
        code.character = 0;
        code.status &= ~static_cast<u32>(OrbisImeKeycodeState::CHARACTER_VALID);
        client.QueueEvent(event, link);
        return;
    }
    const bool changeable =
        ResolveImeExternalKeyboardMode(variant, ~0U) != 0 && variant != ImeKbVariant::Japanese &&
        variant != ImeKbVariant::Chinese_CN && variant != ImeKbVariant::Chinese_TW &&
        variant != ImeKbVariant::Chinese_HK;
    std::u16string characters;
    if (changeable) {
        OrbisImeParamExtended settings{};
        settings.ext_keyboard_mode = ((output.mode & 2U) ? 0x04000000U : 0U) |
                                     ((output.mode & 32U) ? 0U : 1U) |
                                     ((output.mode & 64U) ? 0U : 2U);
        const auto alphabet = ImeAlphabetKey(key.scancode, key.mod, settings, variant);
        if (alphabet) {
            char text[5]{};
            ImTextCharToUtf8(text, alphabet);
            const bool keypad = (key.scancode >= SDL_SCANCODE_KP_DIVIDE &&
                                 key.scancode <= SDL_SCANCODE_KP_PERIOD) ||
                                key.scancode == SDL_SCANCODE_KP_EQUALS ||
                                key.scancode == SDL_SCANCODE_KP_COMMA;
            auto mapped =
                TransformImeExternalText(text, variant, settings.ext_keyboard_mode, !keypad);
            for (const char* p = mapped.c_str(); *p;) {
                unsigned int character = 0;
                p += ImTextCharFromUtf8(&character, p, nullptr);
                if (character <= 0xffff) {
                    characters += static_cast<char16_t>(character);
                }
            }
            if (variant == ImeKbVariant::Japanese_Gojuon) {
                characters = ImeKeyboardKanaText(characters, (output.mode & 8U) != 0,
                                                 (output.mode & 16U) != 0);
            }
        }
    } else if (code.status & static_cast<u32>(OrbisImeKeycodeState::CHARACTER_VALID)) {
        characters += code.character;
    }
    code.character = 0;
    code.status &= ~static_cast<u32>(OrbisImeKeycodeState::CHARACTER_VALID);
    if (characters.empty()) {
        if (key.scancode < SDL_SCANCODE_LCTRL || key.scancode > SDL_SCANCODE_RGUI) {
            output.previous_character = 0;
        }
        client.QueueEvent(event, link);
        return;
    }
    bool replace = false;
    if (!(output.mode & 4U) && output.previous_character && characters.size() == 1) {
        const auto original = characters.front();
        if (variant == ImeKbVariant::Greek && original == u' ' &&
            std::u16string_view(u"΄¨΅").contains(output.previous_character)) {
            output.previous_character = 0;
            client.QueueEvent(event, link);
            return;
        }
        auto combined = CombineImeKeyboardCharacter(output.previous_character, original, variant);
        if (combined.size() > 1 && combined.front() == output.previous_character) {
            combined.erase(combined.begin());
        } else {
            replace = combined != characters ||
                      (variant == ImeKbVariant::Greek &&
                       UpdateImeGreekDeadKey(output.previous_character, original) != 0 &&
                       std::u16string_view(u"΄¨΅").contains(output.previous_character));
        }
        characters = std::move(combined);
    }
    for (std::size_t i = 0; i < characters.size(); ++i) {
        auto output = event;
        output.param.keycode.character = characters[i];
        output.param.keycode.status |= static_cast<u32>(OrbisImeKeycodeState::CHARACTER_VALID);
        if (replace && i == 0) {
            output.param.keycode.status |=
                static_cast<u32>(OrbisImeKeycodeState::REPLACE_CHARACTER);
        }
        if (i + 1 < characters.size()) {
            output.param.keycode.status |= static_cast<u32>(OrbisImeKeycodeState::CONTINUOUS_EVENT);
        }
        client.QueueEvent(output, link, i + 1 == characters.size());
    }
    output.previous_character = characters.back();
}

void QueueFilteredInput(KeyboardInput input, bool before_queued_input = false) {
    SDL_Event wake{};
    wake.type = SDL_EVENT_IME_KEYBOARD;
    wake.user.code = static_cast<Sint32>(ime_generation);
    if (filtered_input.size() >= MaxKeyboardEvents || !SDL_PushEvent(&wake)) {
        ime_keyboard_overflow = true;
        return;
    }
    if (before_queued_input) {
        filtered_input.push_front(std::move(input));
    } else {
        filtered_input.push_back(std::move(input));
    }
}

void ReplayInput(KeyboardInput input) {
    std::scoped_lock lock(input_mutex);
    const auto activity = SystemService::GetApplicationActivity();
    if (input.generation != ime_generation || activity.background ||
        !RawImeAcceptsKeyboard(activity)) {
        return;
    }
    if (input.event.type == SDL_EVENT_TEXT_INPUT) {
        input.external_mode = ResolveImeExternalKeyboardMode(input.variant, ime_method_state);
    }
    QueueFilteredInput(std::move(input));
}

} // namespace

void DiscardImeKeyboardContexts() {
    std::scoped_lock lock(input_mutex);
    for (const auto& event : ImGui::GetCurrentContext()->InputEventsTrail) {
        keyboard_event_contexts.erase(event.EventId);
    }
}

bool TrackImeKeyboardEvents(const SDL_Event* event, u32 first, u32 last) {
    if (event != context_event || !event_context) {
        return true;
    }
    const auto context = std::exchange(event_context, std::nullopt);
    context_event = nullptr;
    std::scoped_lock lock(input_mutex);
    const auto activity = SystemService::GetApplicationActivity();
    if (context->generation != ime_generation || activity.background ||
        !RawImeAcceptsKeyboard(activity)) {
        return false;
    }
    if (last - first > MaxKeyboardEvents - keyboard_event_contexts.size()) {
        ime_keyboard_overflow = true;
        return false;
    }
    for (auto id = first; id != last; ++id) {
        keyboard_event_contexts.insert_or_assign(id, *context);
    }
    return true;
}

std::optional<ImeKeyboardEventContext> TakeImeKeyboardEventContext(u32 event_id) {
    std::scoped_lock lock(input_mutex);
    const auto found = keyboard_event_contexts.find(event_id);
    if (found == keyboard_event_contexts.end()) {
        return std::nullopt;
    }
    auto context = std::move(found->second);
    keyboard_event_contexts.erase(found);
    return context;
}

std::optional<ImeKeyboardContext> GetImeExternalKeyboardContext(bool settled_only) {
    std::scoped_lock lock(input_mutex);
    if (!ime_active ||
        (False(ime_extended.option & OrbisImeExtOption::INIT_EXT_KEYBOARD_MODE) &&
         !ime_extended.ext_keyboard_filter && (!settled_only || !ime_eisuu_mode_active))) {
        return std::nullopt;
    }
    if (settled_only &&
        (!keyboard_input.empty() || !filtered_input.empty() || !keyboard_event_contexts.empty())) {
        return std::nullopt;
    }
    return ImeKeyboardContext{
        ime_variant, ResolveImeExternalKeyboardMode(ime_variant, ime_method_state), ime_generation};
}

bool IsCurrentImeKeyboardInput(u64 generation) {
    std::scoped_lock lock(input_mutex);
    return ime_active && generation == ime_generation;
}

void SetImeKeyboardCompositionState(bool preedit, bool selected) {
    std::scoped_lock lock(input_mutex);
    ime_method_state = (ime_method_state & ~0x03000000U) | (preedit ? 0x01000000U : 0U) |
                       (selected ? 0x02000000U : 0U);
}

ImeKeyboardLink QueueImeOskKey(ImeKbKeyAction action, const char* text, ImeKbVariant variant,
                               bool uppercase, bool repeat, bool shortcut) {
    if (action == ImeKbKeyAction::None) {
        return {};
    }
    std::scoped_lock lock(input_mutex);
    const auto client = keyboard_client;
    const auto activity = SynchronizeKeyboardActivity();
    if (!client || activity.background || !RawImeAcceptsKeyboard(activity) ||
        client->IsAborted(activity) || !IsOskResourceConnected(*client) ||
        (repeat && False(client->param.option & OrbisImeKeyboardOption::Repeat))) {
        return {};
    }
    SDL_Scancode key = SDL_SCANCODE_UNKNOWN;
    std::string_view characters;
    switch (action) {
    case ImeKbKeyAction::Character:
        characters = text ? text : "";
        break;
    case ImeKbKeyAction::Space:
        key = SDL_SCANCODE_SPACE;
        characters = " ";
        break;
    case ImeKbKeyAction::Tab:
        key = SDL_SCANCODE_TAB;
        characters = "\t";
        break;
    case ImeKbKeyAction::NewLine:
    case ImeKbKeyAction::Done:
        key = SDL_SCANCODE_RETURN;
        characters = "\r";
        break;
    case ImeKbKeyAction::Backspace:
        key = SDL_SCANCODE_BACKSPACE;
        break;
    case ImeKbKeyAction::ArrowLeft:
        key = SDL_SCANCODE_LEFT;
        break;
    case ImeKbKeyAction::ArrowRight:
        key = SDL_SCANCODE_RIGHT;
        break;
    case ImeKbKeyAction::ArrowUp:
        key = SDL_SCANCODE_UP;
        break;
    case ImeKbKeyAction::ArrowDown:
        key = SDL_SCANCODE_DOWN;
        break;
    case ImeKbKeyAction::Shift:
        key = SDL_SCANCODE_LSHIFT;
        break;
    default:
        return {};
    }
    OrbisImeKeycode code{};
    code.type = KeyboardType(variant);
    osk_keyboard_type = code.type;
    code.user_id = KeyboardResourceUser(ime_user_id);
    code.resource_id = OskResourceId;
    code.status = static_cast<u32>(OrbisImeKeycodeState::FROM_OSK) |
                  (shortcut ? static_cast<u32>(OrbisImeKeycodeState::FROM_OSK_SHORTCUT) : 0U) |
                  (uppercase ? static_cast<u32>(OrbisImeKeycodeState::MODIFIER_L_SHIFT) : 0U);
    if (!characters.empty()) {
        unsigned int character = 0;
        ImTextCharFromUtf8(&character, characters.data(), characters.data() + characters.size());
        if (character <= 0xffff && (character < 0xd800 || character > 0xdfff)) {
            code.character = static_cast<char16_t>(character);
            code.status |= static_cast<u32>(OrbisImeKeycodeState::CHARACTER_VALID);
        }
        if (key == SDL_SCANCODE_UNKNOWN) {
            for (int scan = SDL_SCANCODE_A; scan <= SDL_SCANCODE_SLASH; ++scan) {
                for (auto modifiers : {SDL_KMOD_NONE, SDL_KMOD_SHIFT}) {
                    OrbisImeParamExtended settings{};
                    settings.ext_keyboard_mode = 0x04000001U;
                    const auto alphabet = ImeAlphabetKey(static_cast<SDL_Scancode>(scan), modifiers,
                                                         settings, variant);
                    char encoded[5]{};
                    ImTextCharToUtf8(encoded, alphabet);
                    if (alphabet &&
                        (characters == encoded ||
                         characters == TransformImeExternalText(encoded, variant,
                                                                settings.ext_keyboard_mode))) {
                        key = static_cast<SDL_Scancode>(scan);
                        break;
                    }
                }
                if (key != SDL_SCANCODE_UNKNOWN) {
                    break;
                }
            }
        }
    }
    code.keycode = static_cast<u16>(key);
    if (key != SDL_SCANCODE_UNKNOWN) {
        code.status |= static_cast<u32>(OrbisImeKeycodeState::KEYCODE_VALID);
    }
    std::u16string output;
    for (const char* p = characters.data(); p && p < characters.data() + characters.size();) {
        unsigned int character = 0;
        p += ImTextCharFromUtf8(&character, p, characters.data() + characters.size());
        if (character <= 0xffff && (character < 0xd800 || character > 0xdfff)) {
            output += static_cast<char16_t>(character);
        }
    }
    const auto count = std::max<std::size_t>(1, output.size());
    if (keyboard_input.size() + count + 1 > MaxKeyboardEvents) {
        client->event_overflow = true;
        return {};
    }
    const auto received_at = SDL_GetTicksNS();
    if (!client->repeating_keys.empty()) {
        QueueKeyboardRepeats(client, received_at, count + 1);
    }
    KeyboardInput input{};
    input.client = client;
    input.generation = ime_generation;
    input.event.type = SDL_EVENT_KEY_DOWN;
    input.event.key.timestamp = received_at;
    input.event.key.repeat = repeat;
    const auto link = MakeImeKeyboardLink(*client, false);
    for (std::size_t i = 0; i < count; ++i) {
        input.osk_code = code;
        if (!output.empty()) {
            input.osk_code->character = output[i];
        }
        if (i + 1 < count) {
            input.osk_code->status |= static_cast<u32>(OrbisImeKeycodeState::CONTINUOUS_EVENT);
        } else {
            input.link = link;
        }
        keyboard_input.push_back(input);
    }
    input.osk_code = code;
    input.event.type = SDL_EVENT_KEY_UP;
    input.osk_code->character = 0;
    input.osk_code->status &= ~static_cast<u32>(OrbisImeKeycodeState::CHARACTER_VALID);
    input.link.reset();
    keyboard_input.push_back(std::move(input));
    return link;
}

void InitializeImeKeyboard() {
    int count = 0;
    auto* keyboards = SDL_GetKeyboards(&count);
    std::scoped_lock lock(input_mutex);
    for (int i = 0; keyboards && i < count; ++i) {
        GetPhysicalKeyboardResource(keyboards[i]);
    }
    SDL_free(keyboards);
    if (keyboard_resources.empty() && SDL_HasKeyboard()) {
        GetPhysicalKeyboardResource(0);
    }
}

bool IsImeKeyboardActive() {
    return ime_active;
}

void ConfigureImeKeyboard(bool active, s32 user_id, const OrbisImeParamExtended* extended,
                          OrbisImeOption options, OrbisImeEventHandler handler,
                          u64 application_deactivations) {
    std::scoped_lock api_lock(GetImeMutex());
    std::scoped_lock lock(input_mutex);
    const auto& client = keyboard_client;
    const auto activity = SynchronizeKeyboardActivity();
    if (client && !activity.background && !client->IsAborted(activity) &&
        !client->repeating_keys.empty()) {
        QueueKeyboardRepeats(client, SDL_GetTicksNS(), 2);
    }
    const auto previous_roster = client ? GetKeyboardRoster(*client) : KeyboardRoster{};
    const bool had_osk = client && IsOskResourceConnected(*client);
    const auto previous_osk_user = KeyboardResourceUser(ime_user_id);
    const auto previous_osk_type = osk_keyboard_type;
    ++ime_generation;
    ime_active = active;
    ime_resume_limit = active && True(options & OrbisImeOption::DISABLE_RESUME)
                           ? std::optional{application_deactivations}
                           : std::nullopt;
    ime_variant = active ? KeyboardVariant() : ImeKbVariant::Automatic;
    osk_keyboard_type = active ? KeyboardType(ime_variant) : OrbisImeKeyboardType::NONE;
    ime_dead_key = 0;
    ime_keypad_keys.fill(SDL_SCANCODE_UNKNOWN);
    ime_user_id = user_id;
    ime_event_handler = handler;
    ime_extended = extended ? *extended : OrbisImeParamExtended{};
    if (False(ime_extended.option & OrbisImeExtOption::INIT_EXT_KEYBOARD_MODE)) {
        constexpr auto default_mode = OrbisImeInitExtKeyboardMode::INPUT_METHOD_STATE_NATIVE |
                                      OrbisImeInitExtKeyboardMode::DISABLE_ARABIC_INDIC_NUMERALS |
                                      OrbisImeInitExtKeyboardMode::ENABLE_FORMAT_CHARACTERS;
        ime_extended.ext_keyboard_mode = static_cast<u32>(default_mode);
    }
    ime_method_state = ResolveImeExternalKeyboardMode(ime_variant, ime_extended.ext_keyboard_mode);
    ime_shift_pending = false;
    ime_eisuu_enables_caps = True(options & OrbisImeOption::USE_JAPANESE_EISUU_KEY_AS_CAPSLOCK);
    ime_eisuu_mode_active = false;
    ime_caps_locked = active && (SDL_GetModState() & SDL_KMOD_CAPS);
    ime_caps_text.reset();
    std::erase_if(keyboard_input, [&client](const KeyboardInput& input) {
        return !client || input.client.lock() != client;
    });
    filtered_input.clear();
    ime_keyboard_overflow = false;
    discard_filtered_text = false;
    const auto osk_user = KeyboardResourceUser(ime_user_id);
    const bool has_osk = client && IsOskResourceConnected(*client);
    if (client && !client->repeating_keys.empty()) {
        if (!client->ReceivesKeycodes(active)) {
            client->repeating_keys.clear();
        } else if (has_osk) {
            const auto ids = GetKeyboardResources(GetKeyboardRoster(*client), EveryoneUserId);
            std::erase_if(client->repeating_keys, [&ids](const RepeatingKey& key) {
                return !std::ranges::contains(ids, key.resource_id);
            });
        }
    }
    if (had_osk && (!has_osk || previous_osk_user != osk_user)) {
        RememberDisconnectedKeyboard(OskResourceId, previous_osk_user,
                                     OrbisImeKeyboardDeviceType::Osk, previous_osk_type);
    }
    QueueKeyboardRosterChanges(client, previous_roster,
                               has_osk ? SDL_EVENT_KEYBOARD_ADDED : SDL_EVENT_KEYBOARD_REMOVED);
}

bool ProcessImeKeyboardEvent(SDL_Event& event) {
    context_event = nullptr;
    event_context.reset();
    const bool key_event = event.type == SDL_EVENT_KEY_DOWN || event.type == SDL_EVENT_KEY_UP;
    const bool topology_event =
        event.type == SDL_EVENT_KEYBOARD_ADDED || event.type == SDL_EVENT_KEYBOARD_REMOVED;
    const bool focus_lost = event.type == SDL_EVENT_WINDOW_FOCUS_LOST;
    if (!key_event && !topology_event && !focus_lost && event.type != SDL_EVENT_TEXT_INPUT &&
        event.type != SDL_EVENT_IME_KEYBOARD) {
        return false;
    }
    std::scoped_lock lock(input_mutex);
    const auto& client = keyboard_client;
    const auto activity = SynchronizeKeyboardActivity();
    const bool receive_keyboard = client && !client->IsAborted(activity);
    const bool repeat_each_key = receive_keyboard && client->RepeatsEachKey();
    if (activity.background && (key_event || event.type == SDL_EVENT_TEXT_INPUT)) {
        return event.type != SDL_EVENT_KEY_UP;
    }
    u64 now = 0;
    if (repeat_each_key && (key_event || topology_event || focus_lost)) {
        now = SDL_GetTicksNS();
        QueueKeyboardRepeats(client, now, 3);
    }
    if (focus_lost) {
        ResetKeyboardInputState();
        return false;
    }
    if (event.type == SDL_EVENT_IME_KEYBOARD) {
        if (filtered_input.empty() || event.user.code != static_cast<Sint32>(ime_generation)) {
            return true;
        }
        auto input = std::move(filtered_input.front());
        filtered_input.pop_front();
        if (input.generation != ime_generation || activity.background ||
            !RawImeAcceptsKeyboard(activity)) {
            return true;
        }
        event = input.event;
        const auto variant = input.variant == ImeKbVariant::Automatic ? ime_variant : input.variant;
        auto replay_extended = ime_extended;
        if (input.external_mode) {
            replay_extended.ext_keyboard_mode = *input.external_mode;
        }
        if (event.type == SDL_EVENT_KEY_DOWN && input.normalize_text && ime_dead_key) {
            if (event.key.scancode == SDL_SCANCODE_BACKSPACE) {
                ime_dead_key = 0;
                return true;
            }
            if (event.key.scancode == SDL_SCANCODE_ESCAPE ||
                event.key.scancode == SDL_SCANCODE_RETURN) {
                ime_dead_key = 0;
            }
        }
        if (event.type == SDL_EVENT_KEY_DOWN || event.type == SDL_EVENT_KEY_UP) {
            NormalizeImeKeypadEvent(event.key);
            event.key.key = SDL_GetKeyFromScancode(event.key.scancode, event.key.mod, true);
            if (input.synthesize_text && event.type == SDL_EVENT_KEY_DOWN) {
                const auto character =
                    input.normalize_text ? ImeAlphabetKey(event.key.scancode, event.key.mod,
                                                          replay_extended, variant)
                    : (event.key.mod & (SDL_KMOD_CTRL | SDL_KMOD_ALT | SDL_KMOD_GUI)) == 0
                        ? SDL_GetKeyFromScancode(event.key.scancode, event.key.mod, false)
                        : 0;
                if (character >= 0x20 && character <= 0xffff) {
                    char text[5]{};
                    ImTextCharToUtf8(text, character);
                    KeyboardInput text_input{};
                    text_input.event.type = SDL_EVENT_TEXT_INPUT;
                    text_input.event.text.windowID = event.key.windowID;
                    text_input.text = text;
                    if (input.normalize_text) {
                        text_input.text = ImeExternalKeyText(
                            character, event.key.scancode, replay_extended, variant, ime_dead_key);
                        if (text_input.text.empty()) {
                            return false;
                        }
                    }
                    text_input.generation = input.generation;
                    text_input.external_mode = input.external_mode;
                    text_input.variant = variant;
                    text_input.link = input.link;
                    QueueFilteredInput(std::move(text_input), true);
                }
            }
        }
        if (event.type == SDL_EVENT_TEXT_INPUT) {
            static thread_local std::string text;
            text = std::move(input.text);
            event.text.text = text.c_str();
        }
        if (input.external_mode || input.link) {
            context_event = &event;
            const auto mode = input.external_mode
                                  ? std::optional{ImeKeyboardContext{variant, *input.external_mode,
                                                                     input.generation}}
                                  : std::nullopt;
            event_context = ImeKeyboardEventContext{mode, std::move(input.link), input.generation};
        }
        return false;
    }
    if (topology_event) {
        const auto default_user = KeyboardResourceUser(client ? client->user_id : EveryoneUserId);
        const auto before = client ? GetKeyboardRoster(*client) : KeyboardRoster{};
        if (event.type == SDL_EVENT_KEYBOARD_ADDED && event.kdevice.which != 0) {
            DisconnectPhysicalKeyboard(0, default_user);
            GetPhysicalKeyboardResource(event.kdevice.which);
        } else if (event.type == SDL_EVENT_KEYBOARD_REMOVED) {
            DisconnectPhysicalKeyboard(event.kdevice.which, default_user);
        }
        QueueKeyboardRosterChanges(client, before, event.type);
        return false;
    }
    const auto* keyboard = key_event ? FindPhysicalKeyboard(event.key.which) : nullptr;
    if (!keyboard && event.type == SDL_EVENT_KEY_DOWN) {
        const auto before = client ? GetKeyboardRoster(*client) : KeyboardRoster{};
        keyboard = &GetPhysicalKeyboardResource(event.key.which);
        QueueKeyboardRosterChanges(client, before, SDL_EVENT_KEYBOARD_ADDED);
    } else if (!keyboard && event.type == SDL_EVENT_KEY_UP && event.key.which != 0) {
        return false;
    }
    const bool other_key = key_event && (event.key.scancode < SDL_SCANCODE_LCTRL ||
                                         event.key.scancode > SDL_SCANCODE_RGUI);
    if (event.type == SDL_EVENT_KEY_DOWN && other_key) {
        keyboard_text_source.reset();
        if (keyboard) {
            keyboard_text_source = KeyboardTextSource{event.key.windowID, keyboard->resource_id,
                                                      keyboard->assigned_user, event.key.scancode};
        }
    } else if (event.type == SDL_EVENT_KEY_UP && keyboard && keyboard_text_source &&
               event.key.windowID == keyboard_text_source->window_id &&
               keyboard->resource_id == keyboard_text_source->resource_id &&
               event.key.scancode == keyboard_text_source->scancode) {
        keyboard_text_source->link.reset();
    }
    const auto* text_source =
        !key_event && keyboard_text_source && keyboard_text_source->window_id == event.text.windowID
            ? &*keyboard_text_source
            : nullptr;
    const auto resource_id = keyboard      ? keyboard->resource_id
                             : text_source ? text_source->resource_id
                                           : 0U;
    const auto assigned_user = keyboard      ? keyboard->assigned_user
                               : text_source ? text_source->assigned_user
                                             : -1;
    const bool active = RawImeAcceptsKeyboard(activity);
    const bool disabled = True(ime_extended.disable_device & OrbisImeDisableDevice::EXT_KEYBOARD);
    const bool foreign_input = active && assigned_user >= 0 && ime_user_id >= 0 &&
                               ime_user_id != EveryoneUserId && assigned_user != ime_user_id;
    const bool capture =
        active && (True(ime_extended.option & OrbisImeExtOption::INIT_EXT_KEYBOARD_MODE) ||
                   ime_extended.ext_keyboard_filter || disabled || foreign_input);
    const bool route = capture && !disabled && !foreign_input;
    const auto user_id = assigned_user >= 0 ? assigned_user
                         : client           ? KeyboardResourceUser(client->user_id)
                                            : -1;
    bool receive =
        receive_keyboard && client->ReceivesKeycodes(active) && client->ReceivesUser(user_id);
    if (key_event && receive) {
        const auto ids = GetKeyboardResources(GetKeyboardRoster(*client), EveryoneUserId);
        receive =
            keyboard && std::ranges::contains(ids, resource_id) &&
            (!event.key.repeat ||
             (!repeat_each_key && True(client->param.option & OrbisImeKeyboardOption::Repeat)));
    }
    const bool input_admitted = keyboard_input.size() < MaxKeyboardEvents;
    if (repeat_each_key && key_event) {
        UpdateKeyboardRepeat(*client, event.key, resource_id, user_id, receive && input_admitted,
                             now);
    }
    ImeKeyboardLink link;
    if (text_source) {
        link = text_source->link.lock();
        if (!IsCurrentKeyboardLink(link)) {
            link.reset();
        }
    } else if (client && receive && input_admitted && active && !disabled && !foreign_input &&
               event.type == SDL_EVENT_KEY_DOWN && other_key) {
        link = MakeImeKeyboardLink(*client, true);
    }
    if (receive || route) {
        if (input_admitted) {
            KeyboardInput input{event, {}, ime_generation};
            input.route_to_ime = route;
            input.resource_id = resource_id;
            input.assigned_user = assigned_user;
            input.link = link;
            if (receive) {
                input.client = client;
                input.user_id = user_id;
            }
            if (key_event) {
                input.event.key.timestamp = repeat_each_key ? now : SDL_GetTicksNS();
                input.character = SDL_GetKeyFromScancode(event.key.scancode, event.key.mod, false);
                if (link && keyboard_text_source && input.character >= 0x20 &&
                    input.character <= 0x10ffff) {
                    keyboard_text_source->link = link;
                }
            } else {
                input.text = event.text.text;
            }
            keyboard_input.push_back(std::move(input));
        } else {
            ime_keyboard_overflow |= route;
            if (receive) {
                client->event_overflow = true;
            }
        }
    }
    if (active && !capture) {
        if (key_event) {
            if (IsJapaneseKeyboard(ime_variant)) {
                const auto modifiers = event.key.mod;
                ApplyRawImeCapsLock(event.key);
                if (event.type == SDL_EVENT_KEY_DOWN) {
                    ime_caps_text.reset();
                    if (modifiers != event.key.mod) {
                        const auto original =
                            SDL_GetKeyFromScancode(event.key.scancode, modifiers, false);
                        const auto replacement =
                            SDL_GetKeyFromScancode(event.key.scancode, event.key.mod, false);
                        if (original != replacement && original >= 0x20 && original <= 0x10ffff &&
                            replacement >= 0x20 && replacement <= 0x10ffff) {
                            ime_caps_text = ImeCapsText{event.key.windowID, original, replacement};
                        }
                    }
                    ime_eisuu_mode_active |=
                        !event.key.repeat &&
                        IsJapaneseAlphanumericKey(ime_variant, event.key.scancode);
                }
                UpdateKeyboardMethod(ime_variant, event.key, ime_method_state, ime_shift_pending);
            }
            NormalizeImeKeypadEvent(event.key);
        } else {
            ApplyRawImeCapsText(event);
        }
        if (ime_eisuu_mode_active || link) {
            context_event = &event;
            const auto mode =
                ime_eisuu_mode_active
                    ? std::optional{ImeKeyboardContext{
                          ime_variant,
                          ResolveImeExternalKeyboardMode(ime_variant, ime_method_state),
                          ime_generation}}
                    : std::nullopt;
            event_context = ImeKeyboardEventContext{mode, std::move(link), ime_generation};
        }
    }
    return capture;
}

bool TakeImeKeyboardOverflow() {
    std::scoped_lock lock(input_mutex);
    return std::exchange(ime_keyboard_overflow, false);
}

bool HasImeKeyboardHandler(OrbisImeEventHandler handler) {
    std::scoped_lock api_lock(GetImeMutex());
    return keyboard_client && keyboard_client->param.handler == handler;
}

bool IsImeKeyboardEventPending(const ImeKeyboardLink& link) {
    return IsCurrentKeyboardLink(link) && !link->submitted;
}

ImeKeyboardLink RecordImeKeyboardEvent(const ImeKeyboardLink& link, char16_t input_character) {
    if (!link) {
        return {};
    }
    if (link->use) {
        ImeKeyboardUse pending{};
        const auto kind =
            input_character ? ImeKeyboardUse::Kind::DirectText : ImeKeyboardUse::Kind::Operation;
        link->use->compare_exchange_strong(pending, ImeKeyboardUse{kind, input_character});
    }
    return link->pair_callbacks ? link : ImeKeyboardLink{};
}

void DispatchQueuedImeKeyboard(OrbisImeEventHandler handler,
                               std::unique_lock<std::recursive_mutex>& api_lock,
                               const ImeKeyboardLink& before) {
    if (dispatching || (before && (!IsCurrentKeyboardLink(before) || !before->queued))) {
        return;
    }
    const auto client = keyboard_client;
    dispatching = true;
    SCOPE_EXIT {
        dispatching = false;
    };
    DrainKeyboardEvents(client, handler, api_lock, true, before);
}

void DispatchPairedImeKeyboard(const ImeKeyboardLink& link,
                               std::unique_lock<std::recursive_mutex>& api_lock) {
    if (dispatching || SystemService::GetApplicationActivity().background ||
        !IsCurrentKeyboardLink(link) || !link->queued) {
        return;
    }
    const auto client = keyboard_client;
    if (client->events.empty() || !client->events.front().can_pair ||
        client->events.front().link.lock() != link) {
        return;
    }
    dispatching = true;
    SCOPE_EXIT {
        dispatching = false;
    };
    SendKeyboardEvent(*client, api_lock, true);
}

Error DispatchImeKeyboard(OrbisImeEventHandler handler, const RtcImports* rtc,
                          std::unique_lock<std::recursive_mutex>& api_lock, bool combined) {
    if (dispatching) {
        return Error::OK;
    }
    dispatching = true;
    SCOPE_EXIT {
        dispatching = false;
    };
    std::deque<KeyboardInput> inputs;
    std::shared_ptr<KeyboardClient> client;
    OrbisImeParamExtended extended;
    ImeKbVariant variant;
    s32 user_id;
    u64 generation;
    bool active;
    bool overflow = false;
    bool abort_keyboard = false;
    {
        std::scoped_lock lock(input_mutex);
        const auto activity = SynchronizeKeyboardActivity();
        client = keyboard_client;
        abort_keyboard = client && client->IsAborted(activity);
        if (!activity.background) {
            if (client && !abort_keyboard && !client->repeating_keys.empty()) {
                QueueKeyboardRepeats(client, SDL_GetTicksNS());
            }
            inputs.swap(keyboard_input);
        }
        extended = ime_extended;
        variant = ime_variant;
        user_id = ime_user_id;
        generation = ime_generation;
        active = RawImeAcceptsKeyboard(activity);
        if (client && client->param.handler == handler && !abort_keyboard) {
            overflow = client->event_overflow.exchange(false);
        }
    }
    if (abort_keyboard && !client->abort_reported && client->param.handler == handler) {
        client->abort_reported = true;
        client->events.clear();
        client->event_overflow = false;
        OrbisImeEvent event{};
        event.id = OrbisImeEventId::KeyboardAbort;
        client->QueueEvent(event);
    }
    const auto keyboard_variant = inputs.empty() ? ImeKbVariant::Automatic : KeyboardVariant();
    const auto keyboard_type = KeyboardType(keyboard_variant);
    std::optional<std::pair<u64, Rtc::OrbisRtcTick>> clock_sample;
    const auto timestamp_for = [&clock_sample, rtc](u64 received_at) {
        if (!clock_sample) {
            auto& [monotonic, tick] = clock_sample.emplace(SDL_GetTicksNS(), Rtc::OrbisRtcTick{});
            rtc->sceRtcGetCurrentTick(&tick);
        }
        const auto& [monotonic, tick] = *clock_sample;
        const u64 age_us = SDL_NS_TO_US(monotonic - std::min(monotonic, received_at));
        return Rtc::OrbisRtcTick{tick.tick - std::min(tick.tick, age_us)};
    };
    bool discard_text = discard_filtered_text;
    const bool managed_mode = True(extended.option & OrbisImeExtOption::INIT_EXT_KEYBOARD_MODE) ||
                              extended.ext_keyboard_filter;
    const bool normalize_text = managed_mode && ResolveImeExternalKeyboardMode(variant, ~0U) != 0;
    for (std::size_t i = 0; i < inputs.size(); ++i) {
        auto input = std::move(inputs[i]);
        const auto type = input.event.type;
        const bool receive = client && !abort_keyboard && input.client.lock() == client;
        const auto link = input.link;
        SCOPE_EXIT {
            if (link && type == SDL_EVENT_KEY_DOWN) {
                link->submitted = true;
            }
        };
        if (input.osk_code) {
            if (receive) {
                OrbisImeEvent event{};
                event.id = type == SDL_EVENT_KEY_UP ? OrbisImeEventId::KeyboardKeycodeUp
                           : input.event.key.repeat ? OrbisImeEventId::KeyboardKeycodeRepeat
                                                    : OrbisImeEventId::KeyboardKeycodeDown;
                event.param.keycode = *input.osk_code;
                event.param.keycode.timestamp = timestamp_for(input.event.key.timestamp);
                client->QueueEvent(event, link);
            }
            continue;
        }
        if (type == SDL_EVENT_KEYBOARD_ADDED || type == SDL_EVENT_KEYBOARD_REMOVED) {
            if (receive) {
                OrbisImeEvent event{};
                event.id = type == SDL_EVENT_KEYBOARD_ADDED
                               ? OrbisImeEventId::KeyboardConnection
                               : OrbisImeEventId::KeyboardDisconnection;
                event.param.resource_id_array = input.resources;
                client->QueueEvent(event);
            }
            continue;
        }
        const bool route = active && input.route_to_ime && input.generation == generation;
        if (type == SDL_EVENT_TEXT_INPUT) {
            if (route && managed_mode && !discard_text &&
                False(extended.disable_device & OrbisImeDisableDevice::EXT_KEYBOARD)) {
                input.variant = variant;
                ReplayInput(std::move(input));
            }
            continue;
        }
        if (!receive && !route) {
            continue;
        }
        OrbisImeKeycode code{};
        const auto raw_user = user_id == EveryoneUserId && input.assigned_user >= 0
                                  ? input.assigned_user
                                  : KeyboardResourceUser(user_id);
        code.keycode = static_cast<u16>(input.event.key.scancode);
        code.status = KeyStatus(input.event.key.mod);
        code.type = keyboard_type;
        code.user_id = receive ? input.user_id : raw_user;
        code.resource_id = input.resource_id;
        code.timestamp = timestamp_for(input.event.key.timestamp);
        if (type == SDL_EVENT_KEY_DOWN && input.event.key.key >= 0x20 &&
            input.event.key.key <= 0xffff &&
            (input.event.key.mod & (SDL_KMOD_CTRL | SDL_KMOD_GUI)) == 0) {
            auto character = input.character;
            if (character < 0x20 || character > 0xffff) {
                character = input.event.key.key;
            }
            code.character = static_cast<char16_t>(character);
            code.status |= static_cast<u32>(OrbisImeKeycodeState::CHARACTER_VALID);
        }
        const bool independent_repeat =
            receive && input.event.key.repeat && client->RepeatsEachKey();
        if (type == SDL_EVENT_KEY_DOWN && !independent_repeat && i + 1 < inputs.size() &&
            inputs[i + 1].event.type == SDL_EVENT_TEXT_INPUT &&
            inputs[i + 1].generation == input.generation &&
            (inputs[i + 1].resource_id == 0 || inputs[i + 1].resource_id == input.resource_id) &&
            inputs[i + 1].event.text.windowID == input.event.key.windowID) {
            unsigned int character = 0;
            ImTextCharFromUtf8(&character, inputs[i + 1].text.c_str(), nullptr);
            if (character > 0 && character <= 0xffff &&
                (character < 0xd800 || character > 0xdfff)) {
                code.character = static_cast<char16_t>(character);
                code.status |= static_cast<u32>(OrbisImeKeycodeState::CHARACTER_VALID);
            }
        }
        if (receive) {
            OrbisImeEvent event{};
            event.id = type == SDL_EVENT_KEY_UP ? OrbisImeEventId::KeyboardKeycodeUp
                       : input.event.key.repeat ? OrbisImeEventId::KeyboardKeycodeRepeat
                                                : OrbisImeEventId::KeyboardKeycodeDown;
            event.param.keycode = code;
            QueueKeyboardOutput(*client, event, input.event.key, keyboard_variant, link);
        }
        if (!route || True(extended.disable_device & OrbisImeDisableDevice::EXT_KEYBOARD)) {
            continue;
        }
        {
            std::scoped_lock lock(input_mutex);
            if (generation != ime_generation) {
                continue;
            }
            if (managed_mode) {
                if (IsJapaneseKeyboard(variant)) {
                    ApplyRawImeCapsLock(input.event.key);
                    code.status = KeyStatus(input.event.key.mod);
                }
                input.method_key = UpdateKeyboardMethod(variant, input.event.key, ime_method_state,
                                                        ime_shift_pending);
                input.variant = variant;
                extended.ext_keyboard_mode =
                    ResolveImeExternalKeyboardMode(variant, ime_method_state);
                input.external_mode = extended.ext_keyboard_mode;
            }
            code.status |= ime_method_state & 0x1f000000U;
        }
        if (!extended.ext_keyboard_filter) {
            if (managed_mode) {
                input.normalize_text = normalize_text;
                input.synthesize_text = normalize_text && !input.method_key &&
                                        type == SDL_EVENT_KEY_DOWN &&
                                        ImeAlphabetKey(input.event.key.scancode,
                                                       input.event.key.mod, extended, variant) != 0;
                if (type == SDL_EVENT_KEY_DOWN) {
                    discard_text = input.method_key || input.synthesize_text;
                }
                ReplayInput(std::move(input));
            }
            continue;
        }
        code.user_id = raw_user;
        const u16 original = code.keycode;
        u16 key = original;
        code.character = 0;
        code.status &= ~static_cast<u32>(OrbisImeKeycodeState::CHARACTER_VALID);
        u32 status = code.status;
        api_lock.unlock();
        const int filtered = extended.ext_keyboard_filter(&code, &key, &status, nullptr);
        api_lock.lock();
        if (filtered != 0) {
            key = original;
            status = code.status;
        }
        {
            std::scoped_lock lock(input_mutex);
            if (generation != ime_generation) {
                continue;
            }
            ime_method_state = (ime_method_state & ~0x1c000000U) |
                               ResolveImeExternalKeyboardMode(variant, status & 0x1c000000U);
            extended.ext_keyboard_mode = ResolveImeExternalKeyboardMode(variant, ime_method_state);
            input.external_mode = extended.ext_keyboard_mode;
        }
        const bool rejected = key == 0 || (status & 1U) == 0;
        if (type == SDL_EVENT_KEY_DOWN) {
            discard_text = rejected;
        }
        if (rejected || key >= SDL_SCANCODE_COUNT) {
            continue;
        }
        input.event.key.scancode = static_cast<SDL_Scancode>(key);
        input.event.key.mod = KeyModifiers(status);
        const bool changed = key != original || status != code.status;
        input.normalize_text = normalize_text;
        input.synthesize_text =
            type == SDL_EVENT_KEY_DOWN && (!input.method_key || key != original) &&
            (changed ||
             (normalize_text && ImeAlphabetKey(input.event.key.scancode, input.event.key.mod,
                                               extended, variant) != 0));
        if (input.synthesize_text || input.method_key) {
            discard_text = true;
        }
        ReplayInput(std::move(input));
    }
    {
        std::scoped_lock lock(input_mutex);
        if (generation == ime_generation) {
            discard_filtered_text = discard_text;
        }
        if (client && client->param.handler == handler && !abort_keyboard) {
            overflow |= client->event_overflow.exchange(false);
        }
    }
    DrainKeyboardEvents(client, handler, api_lock, combined);
    return overflow ? Error::EVENT_OVERFLOW : Error::OK;
}

Error PS4_SYSV_ABI sceImeKeyboardOpen(s32 user_id, const OrbisImeKeyboardParam* param) {
    std::scoped_lock api_lock(GetImeMutex());
    if (!IsImeGuestMemory(param, sizeof(*param))) {
        return Error::INVALID_ADDRESS;
    }
    if (!param->handler) {
        return Error::INVALID_HANDLER;
    }
    if (keyboard_client) {
        return Error::BUSY;
    }
    if (!ValidUser(user_id)) {
        return Error::INVALID_USER_ID;
    }
    s32 sdk = 0;
    Libkernel()->sceKernelGetCompiledSdkVersion(&sdk);
    const u32 allowed = 0xfU | (sdk > 0x24fffff ? 0x10U : 0U) | (sdk > 0x34fffff ? 0x20U : 0U);
    if ((static_cast<u32>(param->option) & ~allowed) != 0) {
        return Error::INVALID_OPTION;
    }
    if (std::ranges::any_of(param->reserved1, [](auto value) { return value != 0; }) ||
        std::ranges::any_of(param->reserved2, [](auto value) { return value != 0; })) {
        return Error::INVALID_RESERVED;
    }
    const auto activity = SystemService::GetApplicationActivity();
    if (activity.background) {
        return Error::NOT_ACTIVE;
    }
    auto client = std::make_shared<KeyboardClient>();
    client->user_id = user_id;
    client->param = *param;
    client->opening_deactivations = activity.deactivations;
    client->initial_caps_locked = (SDL_GetModState() & SDL_KMOD_CAPS) != 0;
    OrbisImeEvent event{};
    event.id = OrbisImeEventId::KeyboardOpen;
    event.param.resource_id_array.user_id = user_id;
    std::scoped_lock lock(input_mutex);
    const auto resources = GetKeyboardResources(GetKeyboardRoster(*client), user_id);
    std::copy(resources.begin(), resources.end(), event.param.resource_id_array.resource_id);
    client->QueueEvent(event);
    keyboard_client = std::move(client);
    ++keyboard_generation;
    return Error::OK;
}

Error PS4_SYSV_ABI sceImeKeyboardClose(s32 user_id) {
    std::scoped_lock api_lock(GetImeMutex());
    if (!keyboard_client) {
        return Error::NOT_OPENED;
    }
    if (keyboard_client->user_id != user_id) {
        return Error::INVALID_USER_ID;
    }
    std::scoped_lock lock(input_mutex);
    std::erase_if(keyboard_input, [](const KeyboardInput& input) {
        return !input.route_to_ime || input.generation != ime_generation;
    });
    keyboard_client.reset();
    ++keyboard_generation;
    return Error::OK;
}

int PS4_SYSV_ABI sceImeKeyboardGetInfo(u32 resource_id, OrbisImeKeyboardInfo* info) {
    std::scoped_lock api_lock(GetImeMutex());
    if (!keyboard_client) {
        return static_cast<int>(Error::NOT_OPENED);
    }
    if (!IsImeGuestMemory(info, sizeof(*info), true)) {
        return static_cast<int>(Error::INVALID_ADDRESS);
    }
    std::scoped_lock lock(input_mutex);
    if (resource_id == OskResourceId && IsOskResourceConnected(*keyboard_client)) {
        *info = KeyboardInfo(KeyboardResourceUser(ime_user_id), OrbisImeKeyboardDeviceType::Osk,
                             osk_keyboard_type, true);
        return static_cast<int>(Error::OK);
    }
    const auto keyboard =
        std::ranges::find(keyboard_resources, resource_id, &PhysicalKeyboard::resource_id);
    if (keyboard != keyboard_resources.end()) {
        *info = KeyboardInfo(keyboard->UserId(KeyboardResourceUser(keyboard_client->user_id)),
                             OrbisImeKeyboardDeviceType::Keyboard, KeyboardType(), true);
        return static_cast<int>(Error::OK);
    }
    const auto history = std::ranges::find(disconnected_keyboards, resource_id,
                                           &std::pair<u32, OrbisImeKeyboardInfo>::first);
    if (history != disconnected_keyboards.end() &&
        (keyboard_client->user_id == EveryoneUserId ||
         keyboard_client->user_id == history->second.user_id)) {
        *info = history->second;
        return static_cast<int>(Error::OK);
    }
    return static_cast<int>(Error::NO_RESOURCE_ID);
}

Error PS4_SYSV_ABI sceImeKeyboardGetResourceId(s32 user_id,
                                               OrbisImeKeyboardResourceIdArray* resources) {
    std::scoped_lock api_lock(GetImeMutex());
    if (!keyboard_client) {
        return Error::NOT_OPENED;
    }
    if (!IsImeGuestMemory(resources, sizeof(*resources), true)) {
        return Error::INVALID_ADDRESS;
    }
    if (!ValidUser(user_id) ||
        (keyboard_client->user_id != user_id && keyboard_client->user_id != EveryoneUserId &&
         user_id != EveryoneUserId)) {
        return Error::INVALID_USER_ID;
    }
    *resources = {};
    resources->user_id = user_id;
    std::scoped_lock lock(input_mutex);
    const auto ids = GetKeyboardResources(GetKeyboardRoster(*keyboard_client), user_id);
    std::ranges::copy(ids, resources->resource_id);
    return Error::OK;
}

int PS4_SYSV_ABI sceImeKeyboardSetMode(s32 user_id, u32 mode) {
    std::scoped_lock api_lock(GetImeMutex());
    if (!keyboard_client) {
        return static_cast<int>(Error::NOT_OPENED);
    }
    s32 sdk = 0;
    Libkernel()->sceKernelGetCompiledSdkVersion(&sdk);
    const u32 allowed_mode = sdk < 0x02000000 ? 0x1fU : 0x7fU;
    if ((mode & ~allowed_mode) != 0) {
        return static_cast<int>(Error::INVALID_MODE);
    }
    if (!ValidUser(user_id) || !keyboard_client->ReceivesUser(user_id)) {
        return static_cast<int>(Error::INVALID_USER_ID);
    }
    if (user_id == EveryoneUserId) {
        keyboard_client->default_mode = mode;
        for (auto& entry : keyboard_client->output_states) {
            entry.second.SetMode(mode);
        }
    } else {
        keyboard_client->OutputFor(user_id).SetMode(mode);
    }
    return static_cast<int>(Error::OK);
}

int PS4_SYSV_ABI sceImeKeyboardUpdate(OrbisImeEventHandler handler) {
    std::unique_lock api_lock(GetImeMutex());
    if (!HasImeKeyboardHandler(handler)) {
        return static_cast<int>(Error::NOT_OPENED);
    }
    return static_cast<int>(DispatchImeKeyboard(handler, g_rtc, api_lock));
}

} // namespace Libraries::Ime
