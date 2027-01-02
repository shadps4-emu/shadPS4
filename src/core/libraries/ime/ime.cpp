// SPDX-FileCopyrightText: Copyright 2024-2027 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstring>
#include <mutex>
#include <optional>
#include <string_view>
#include <utility>
#include <queue>
#include "common/logging.h"
#include "common/scope_exit.h"
#include "core/emulator_settings.h"
#include "core/kernel/dynlib.h"
#include "core/kernel/kernel.h"
#include "core/libraries/ime/ime.h"
#include "core/libraries/ime/ime_dialog.h"
#include "core/libraries/ime/ime_imports.h"
#include "core/libraries/ime/ime_keyboard.h"
#include "core/libraries/ime/ime_ui.h"
#include "core/libraries/ime/ime_ui_shared.h"
#include "core/libraries/kernel/process.h"
#include "core/libraries/libs.h"
#include "core/libraries/system/systemservice.h"
#include "core/user_settings.h"

namespace Libraries::Ime {

static std::recursive_mutex g_ime_api_mutex;
static std::shared_ptr<ImeState> g_ime_state;
static std::shared_ptr<ImeUi> g_ime_ui;
static std::atomic<ImeFrontend> g_ime_frontend{ImeFrontend::None};
static std::mutex ime_keyboard_preference_mutex;
static bool ime_keyboard_preference_dirty = false;

std::recursive_mutex& GetImeMutex() {
    return g_ime_api_mutex;
}

bool IsRegisteredImeUser(s32 user_id) {
    return user_id >= 0 && UserManagement.GetUserByID(user_id) != nullptr;
}

bool IsImeGuestMemory(const void* ptr, std::size_t size, bool writable) {
    auto* memory = ::Core::Memory::Instance();
    const auto address = reinterpret_cast<VAddr>(ptr);
    if (!ptr || !memory || !memory->IsValidMapping(address, size)) {
        return false;
    }
    const auto required =
        static_cast<u32>(writable ? ::Core::MemoryProt::CpuReadWrite : ::Core::MemoryProt::CpuRead);
    const auto end = address + size;
    for (auto cursor = address; cursor < end;) {
        VAddr mapping_end = 0;
        u32 protection = 0;
        if (memory->QueryProtection(cursor, nullptr, &mapping_end, &protection) !=
                ::Core::KernelError::Ok ||
            mapping_end <= cursor || (protection & required) != required) {
            return false;
        }
        cursor = mapping_end;
    }
    return true;
}

bool TryAcquireImeFrontend(ImeFrontend frontend) {
    auto expected = ImeFrontend::None;
    return g_ime_frontend.compare_exchange_strong(expected, frontend);
}

void ReleaseImeFrontend(ImeFrontend frontend) {
    g_ime_frontend.compare_exchange_strong(frontend, ImeFrontend::None);
}

static const LibkernelImports* g_libkernel{};
const RtcImports* g_rtc{};
static std::atomic<bool> g_imports_bound{};

const LibkernelImports* Libkernel() {
    if (!g_imports_bound.load(std::memory_order_acquire)) {
        auto& process = Core::CurProc();
        const auto* definition = process.hle_modules.FindModule("libSceIme");
        ASSERT(definition && g_libkernel);
        const auto error = process.p_dynlib.BindHleModuleImports(*definition);
        ASSERT(error == Core::KernelError::Ok);
        g_imports_bound.store(true, std::memory_order_release);
    }
    return g_libkernel;
}

namespace {

constexpr std::size_t ImeWorkSize = 0x5000;

std::size_t ImeTextCapacity(const OrbisImeParam& param) {
    const bool expanded = True(param.option & OrbisImeOption::EXPANDED_PREEDIT_BUFFER);
    const auto preedit_length =
        expanded ? ORBIS_IME_MAX_EXPANDED_PREEDIT_LENGTH : ORBIS_IME_MAX_PREEDIT_LENGTH;
    return static_cast<std::size_t>(param.maxTextLength) + preedit_length + 1;
}

std::optional<u32> ReadImeTextLength(const char16_t* text, u32 limit) {
    auto* memory = ::Core::Memory::Instance();
    auto address = reinterpret_cast<VAddr>(text);
    if (!text || !memory || address % alignof(char16_t) != 0 ||
        !memory->IsValidMapping(address, 1)) {
        return std::nullopt;
    }
    VAddr mapping_end = 0;
    for (u32 length = 0; length < limit; ++length, address += sizeof(char16_t)) {
        if (address >= mapping_end) {
            u32 protection = 0;
            if (memory->QueryProtection(address, nullptr, &mapping_end, &protection) !=
                    ::Core::KernelError::Ok ||
                (protection & static_cast<u32>(::Core::MemoryProt::CpuRead)) == 0 ||
                mapping_end <= address) {
                return std::nullopt;
            }
        }
        if (*reinterpret_cast<const char16_t*>(address) == 0) {
            return length;
        }
    }
    return limit;
}

u32 GetCompiledSdkVersion() {
    s32 ver = 0;
    if (Libkernel()->sceKernelGetCompiledSdkVersion(&ver) != ORBIS_OK) {
        return 0;
    }
    return static_cast<u32>(ver);
}

u32 GetImeOptionMask() {
    const u32 sdk = GetCompiledSdkVersion();
    u32 mask = static_cast<u32>(sdk > 0x14fffff) << 8;
    u32 tmp = mask | 0x70ffU;
    if (sdk > 0x174ffff) {
        tmp = mask | 0x78ffU;
    }
    mask = tmp & 0x69ffU;
    if (sdk > 0x2ffffff) {
        mask = tmp;
    }
    tmp = mask & 0x59ffU;
    if (sdk > 0x34fffff) {
        tmp = mask;
    }
    mask = tmp & 0x39ffU;
    if (sdk > 0x3ffffff) {
        mask = tmp;
    }
    return mask;
}

bool HasInvalidImeOption(u32 option) {
    return (((GetImeOptionMask() ^ 0xfffffdffU) & option) != 0);
}

u64 GetImeLanguageMask() {
    const u32 sdk = GetCompiledSdkVersion();
    u64 mask = (sdk > 0x1ffffff ? 0x1000000ULL : 0ULL) + 0x3fe1fffffULL;
    u64 tmp = mask & 0x3fd1fffffULL;
    if (sdk > 0x24fffff) {
        tmp = mask;
    }
    mask = tmp & 0x2031fffffULL;
    if (sdk > 0x4ffffff) {
        mask = tmp;
    }
    tmp = mask & 0x1ff1fffffULL;
    if (sdk > 0xfffffff) {
        tmp = mask;
    }
    return tmp;
}

bool IsValidImeExtOption(u32 option) {
    const u32 sdk = GetCompiledSdkVersion();
    u32 allow = (sdk < 0x1560000) ? 0x41dfU : 0x4fdfU;
    if ((option & 0x4080U) == 0x4000U) {
        return false;
    }
    if (sdk <= 0x5ffffff) {
        allow &= 0x0fdfU;
    }
    return ((~allow & option) == 0);
}

bool IsValidImeUserId(Libraries::UserService::OrbisUserServiceUserId user_id) {
    const u32 sdk = GetCompiledSdkVersion();
    const u32 uid_u = static_cast<u32>(user_id);

    if (sdk < 0x1500000) {
        if ((uid_u + 1U) < 2U || (uid_u - 0xfeU) < 2U) {
            return true;
        }
        return IsRegisteredImeUser(user_id);
    }

    if (user_id == Libraries::UserService::ORBIS_USER_SERVICE_USER_ID_INVALID ||
        user_id == Libraries::UserService::ORBIS_USER_SERVICE_USER_ID_SYSTEM) {
        return false;
    }
    if (user_id == 0xfe) {
        return true;
    }
    return IsRegisteredImeUser(user_id);
}

bool IsValidImeText(const char16_t* text, u32 length, bool multiline, u32 sdk) {
    if (!text) {
        return false;
    }
    const bool allow_new_line = (sdk >= 0x1560000) && multiline;

    for (u32 i = 0; i < length; ++i) {
        const char16_t ch = text[i];
        if (!allow_new_line && (ch == u'\n' || ch == u'\r')) {
            return false;
        }
        if ((static_cast<u16>(ch) & 0xf800U) == 0xd800U) {
            return false;
        }
        if (ch == u'\0') {
            break;
        }
    }
    return true;
}

bool HasInvalidWorkOverlap(const OrbisImeParam* param) {
    if (!param || !param->inputTextBuffer || !param->work) {
        return false;
    }

    const auto input_addr = reinterpret_cast<uintptr_t>(param->inputTextBuffer);
    const auto work_addr = reinterpret_cast<uintptr_t>(param->work);
    return input_addr <= work_addr
               ? work_addr - input_addr < ImeTextCapacity(*param) * sizeof(char16_t)
               : input_addr - work_addr < ImeWorkSize;
}

} // namespace

static std::vector<ImeKbVariant> GetConfiguredImeKeyboards(s32 user_id) {
    const auto* user = UserManagement.GetUserByID(user_id);
    const auto configured = user && !user->ime_input_languages.empty()
                                ? user->ime_input_languages
                                : EmulatorSettings.GetImeInputLanguages();
    const bool ukrainian_available =
        (GetImeLanguageMask() & static_cast<u64>(OrbisImeLanguage::UKRAINIAN)) != 0;
    const auto compatible_variant = [ukrainian_available](ImeKbVariant variant) {
        return variant == ImeKbVariant::Ukrainian && !ukrainian_available ? ImeKbVariant::English_GB
                                                                          : variant;
    };
    std::vector<ImeKbVariant> result;
    for (const int id : configured) {
        if (const auto* profile = FindImeKeyboardSetting(id)) {
            const auto variant = compatible_variant(profile->variant);
            if (std::ranges::find(result, variant) == result.end()) {
                result.push_back(variant);
            }
        }
    }
    if (result.empty()) {
        result.push_back(ImeKbVariant::English_US);
        const auto language = ResolveImeKeyboardLanguage(static_cast<OrbisImeLanguage>(0),
                                                         EmulatorSettings.GetConsoleLanguage());
        const auto variant = compatible_variant(
            GetImeKeyboardLanguageProfile(language, EmulatorSettings.GetImeKeyboardLayout())
                .variant);
        if (variant != result.front()) {
            result.push_back(variant);
        }
    }
    return result;
}

OrbisImeLanguage GetImeInputLanguages(OrbisImeLanguage supported_languages, OrbisImeOption options,
                                      s32 user_id) {
    const auto supported =
        static_cast<u64>(supported_languages) != 0
            ? supported_languages
            : static_cast<OrbisImeLanguage>(GetImeLanguageMask() & kValidOrbisImeLanguageMask);
    if (user_id == 0xfe) {
        return supported;
    }
    auto configured = static_cast<OrbisImeLanguage>(0);
    for (const auto variant : GetConfiguredImeKeyboards(user_id)) {
        configured |= GetImeKeyboardLanguageProfile(variant).language;
    }
    return ResolveImeInputLanguages(supported, configured, options);
}

std::vector<ImeKbVariant> GetImeInputKeyboards(OrbisImeLanguage languages, OrbisImeOption options,
                                               s32 user_id) {
    auto result = GetOrderedImeKeyboardLanguages(languages, EmulatorSettings.GetConsoleLanguage());
    if (user_id == 0xfe) {
        return result;
    }
    const auto configured = GetConfiguredImeKeyboards(user_id);
    const bool forced = True(options & OrbisImeOption::LANGUAGES_FORCED);
    const bool overlap = std::ranges::any_of(configured, [&](const auto variant) {
        return True(GetImeKeyboardLanguageProfile(variant).language & languages);
    });
    std::erase_if(result, [&](const auto variant) {
        const auto language = GetImeKeyboardLanguageProfile(variant).language;
        const bool language_enabled = std::ranges::any_of(configured, [&](const auto enabled) {
            return GetImeKeyboardLanguageProfile(enabled).language == language;
        });
        if (language_enabled) {
            return std::ranges::find(configured, variant) == configured.end();
        }
        if (!forced && overlap) {
            return true;
        }
        return language == OrbisImeLanguage::JAPANESE &&
               variant != (forced ? ImeKbVariant::Japanese : ImeKbVariant::Japanese_Gojuon);
    });
    return result;
}

std::string GetLastImeKeyboard(s32 user_id) {
    std::scoped_lock lock(ime_keyboard_preference_mutex);
    const auto* user = UserManagement.GetUserByID(user_id);
    return user ? user->ime_last_keyboard : std::string{};
}

void RememberImeKeyboard(s32 user_id, const ImeKbLayoutSelection& selection) {
    if (selection.input_type == OrbisImeType::Number) {
        return;
    }
    std::scoped_lock lock(ime_keyboard_preference_mutex);
    if (auto* user = UserManagement.GetUserByID(user_id)) {
        const auto* name = GetImeKeyboardLanguageProfile(selection.variant).name;
        if (user->ime_last_keyboard != name) {
            user->ime_last_keyboard = name;
            ime_keyboard_preference_dirty = true;
        }
    }
}

void SaveImeKeyboardPreference() {
    std::scoped_lock lock(ime_keyboard_preference_mutex);
    if (ime_keyboard_preference_dirty && UserManagement.Save()) {
        ime_keyboard_preference_dirty = false;
    }
}

class ImeHandler {
public:
    ImeHandler(const OrbisImeParam* param, const OrbisImeParamExtended* extended,
               u64 application_deactivations) {
        m_param.ime = *param;
        m_param.ime_ext = extended ? *extended : OrbisImeParamExtended{};
        g_ime_state = std::make_shared<ImeState>(&m_param.ime);
        g_ime_state->opening_deactivations = application_deactivations;
        g_ime_ui = std::make_shared<ImeUi>(g_ime_state.get(), &m_param.ime, &m_param.ime_ext);
        OrbisImeEvent event{};
        event.id = OrbisImeEventId::Open;
        GetImePanelSize(*param, event.param.rect.width, event.param.rect.height);
        event.param.rect.x = param->posx;
        event.param.rect.y = param->posy;
        g_ime_state->SendEvent(&event);
    }

    Error Update(OrbisImeEventHandler handler, std::unique_lock<std::recursive_mutex>& api_lock) {
        if (!g_ime_state) {
            LOG_ERROR(Lib_Ime, "ImeHandler::Update called without active IME state");
            return Error::INTERNAL;
        }

        auto state = g_ime_state;
        auto ui = g_ime_ui;
        if (state->updating) {
            return Error::OK;
        }
        state->updating = true;
        SCOPE_EXIT {
            state->updating = false;
        };
        const auto callback = handler;
        const auto filter = m_param.ime.filter;
        const u32 max_length = m_param.ime.maxTextLength;
        void* const arg = m_param.ime.arg;
        const auto activity = SystemService::GetApplicationActivity();
        if (!state->aborted && activity.deactivations != state->opening_deactivations &&
            True(m_param.ime.option & OrbisImeOption::DISABLE_RESUME)) {
            state->aborted = true;
            state->abort_pending = true;
            ui->DisableController();
            ConfigureImeKeyboard(false);
            std::scoped_lock queue_lock(state->queue_mutex);
            state->event_queue = {};
            state->event_overflow = false;
            state->lost_text_event = false;
            state->overflow_finish_event.reset();
        }
        const auto keyboard_result = DispatchImeKeyboard(handler, g_rtc, api_lock, true);
        if (keyboard_result != Error::OK || g_ime_state != state) {
            return keyboard_result;
        }
        if (std::exchange(state->abort_pending, false)) {
            OrbisImeEvent event{};
            event.id = OrbisImeEventId::Abort;
            callback(arg, &event);
            return Error::OK;
        }
        const auto application_active = [&] {
            const auto now = SystemService::GetApplicationActivity();
            return !now.background && now.deactivations == activity.deactivations;
        };
        if (state->aborted || !application_active()) {
            return Error::OK;
        }
        {
            std::scoped_lock queue_lock(state->queue_mutex);
            if (state->event_queue.empty() && !state->event_overflow) {
                return TakeImeKeyboardOverflow() ? Error::EVENT_OVERFLOW : Error::OK;
            }
        }
        bool overflow = false;
        constexpr std::size_t max_dispatch_events = ImeState::MaxQueuedEvents + 7;
        for (std::size_t i = 0; i < max_dispatch_events && g_ime_state == state && g_ime_ui == ui &&
                                application_active();
             ++i) {
            std::unique_lock draw_lock(ui->draw_mutex);
            ImeState::QueuedEvent queued;
            {
                std::unique_lock queue_lock(state->queue_mutex);
                if (state->event_queue.empty()) {
                    if (!std::exchange(state->event_overflow, false)) {
                        break;
                    }
                    overflow = true;
                    auto finish = std::exchange(state->overflow_finish_event, std::nullopt);
                    if (finish && finish->device != state->reported_device) {
                        state->event_queue.push(state->CaptureDeviceChange(finish->device));
                    }
                    if (finish && finish->text) {
                        state->event_queue.push(std::move(*finish->text));
                    }
                    const bool active_candidates =
                        std::exchange(ui->candidate_events_active, false);
                    ui->published_candidates.clear();
                    if (active_candidates || state->reported_candidate_list) {
                        OrbisImeEvent cancel{};
                        cancel.id = OrbisImeEventId::CandidateCancel;
                        state->event_queue.push(state->CaptureEvent(cancel, false, -1, {}));
                    }
                    if (finish) {
                        OrbisImeEvent end{};
                        end.id = finish->id;
                        auto queued = state->CaptureEvent(end, false, -1, {});
                        queued.keyboard_link = std::move(finish->keyboard_link);
                        state->event_queue.push(std::move(queued));
                    }
                    const auto previous_device = finish ? finish->device : state->reported_device;
                    if (previous_device != state->input_device) {
                        state->event_queue.push(state->CaptureDeviceChange(state->input_device));
                    }
                    if (std::exchange(state->lost_text_event, false)) {
                        state->event_queue.push(state->CaptureResync());
                    }
                    continue;
                }
                if (IsImeKeyboardEventPending(state->event_queue.front().keyboard_link)) {
                    break;
                }
                queued = std::move(state->event_queue.front());
                state->event_queue.pop();
            }
            if (queued.keyboard_link) {
                draw_lock.unlock();
                DispatchQueuedImeKeyboard(handler, api_lock, queued.keyboard_link);
                draw_lock.lock();
            }
            auto& event = queued.event;
            const bool candidate_event = event.id >= OrbisImeEventId::CandidateListStart &&
                                         event.id <= OrbisImeEventId::CandidateCancel;
            const bool text_event = event.id == OrbisImeEventId::UpdateText ||
                                    event.id == OrbisImeEventId::UpdateCaret || candidate_event;
            const auto still_current = [&] {
                return g_ime_state == state &&
                       (!text_event || queued.revision == state->text_revision) &&
                       (!candidate_event ||
                        queued.candidate_revision == state->candidate_revision) &&
                       (event.id != OrbisImeEventId::UpdateText || queued.text_edit ||
                        queued.caret_revision == state->caret_revision);
            };
            if (!still_current()) {
                continue;
            }
            if (event.id == OrbisImeEventId::UpdateText && !queued.text_edit) {
                queued.text = state->reported_text;
                event.param.text.caret_index =
                    std::min(event.param.text.caret_index, static_cast<u32>(queued.text.size()));
            } else if (queued.resync && !queued.preedit) {
                const auto first =
                    std::mismatch(state->reported_text.begin(), state->reported_text.end(),
                                  queued.text.begin(), queued.text.end())
                        .first;
                auto& edit = event.param.text.text_area[0];
                edit.index = static_cast<u32>(first - state->reported_text.begin());
                edit.length = static_cast<s32>(queued.text.size()) -
                              static_cast<s32>(state->reported_text.size());
            } else if (event.id == OrbisImeEventId::UpdateText && filter && !queued.preedit &&
                       event.param.text.text_area[0].length > 0) {
                const auto original = queued.text;
                auto caret = event.param.text.caret_index;
                draw_lock.unlock();
                const bool filtered = FilterImeText(filter, queued.text, max_length, caret);
                draw_lock.lock();
                if (g_ime_state != state || g_ime_ui != ui ||
                    queued.revision != state->text_revision) {
                    break;
                }
                if (filtered) {
                    event.param.text.caret_index = caret;
                    u32 prefix = 0;
                    while (prefix < state->reported_text.size() && prefix < queued.text.size() &&
                           state->reported_text[prefix] == queued.text[prefix]) {
                        ++prefix;
                    }
                    auto& edit = event.param.text.text_area[0];
                    edit.index = std::min(edit.index, prefix);
                    edit.length = static_cast<s32>(queued.text.size()) -
                                  static_cast<s32>(state->reported_text.size());

                    if (!state->composition.Active() && original == state->CurrentText()) {
                        ConvertOrbisToUTF8(queued.text.data(), queued.text.size(),
                                           state->current_text.begin(),
                                           state->current_text.capacity());
                        state->caret_index = static_cast<int>(caret);
                        state->caret_byte_index = Utf8ByteIndexFromUtf16Index(
                            state->current_text.begin(), state->caret_index);
                        state->caret_dirty = true;
                    }
                }
            }
            if (queued.keyboard_link) {
                if (event.id == OrbisImeEventId::UpdateText && !CanWriteText(*state, queued.text)) {
                    return Error::INVALID_INPUT_TEXT_BUFFER;
                }
                draw_lock.unlock();
                DispatchPairedImeKeyboard(queued.keyboard_link, api_lock);
                draw_lock.lock();
                if (!still_current()) {
                    continue;
                }
            }
            const bool preserve_caret = event.id == OrbisImeEventId::UpdateText &&
                                        queued.caret_revision != state->caret_revision;
            if (preserve_caret) {
                event.param.text.caret_index =
                    std::min(state->reported_caret_index, static_cast<u32>(queued.text.size()));
            }
            if (event.id == OrbisImeEventId::UpdateText) {
                if (!WriteText(*state, queued.text)) {
                    return Error::INVALID_INPUT_TEXT_BUFFER;
                }
                state->reported_preedit.reset();
                for (u32 area = 1; area < std::min(event.param.text.area_num, 4U); ++area) {
                    auto& range = event.param.text.text_area[area];
                    range.index = std::min(range.index, static_cast<u32>(queued.text.size()));
                    range.length = std::clamp(range.length, 0,
                                              static_cast<s32>(queued.text.size() - range.index));
                    if (range.mode == OrbisImeTextAreaMode::Preedit && range.length != 0) {
                        state->reported_preedit = range;
                    }
                }
                event.param.text.str = state->text_buffer;
                state->reported_text = std::move(queued.text);
                state->reported_caret_index = event.param.text.caret_index;
                if (preserve_caret) {
                    ui->SetCaret(event.param.text.caret_index);
                }
            }
            if (event.id == OrbisImeEventId::UpdateCaret) {
                ui->text_select_mode = queued.selection_anchor >= 0;
                ui->text_select_anchor_utf16 = queued.selection_anchor;
            }
            if (event.id == OrbisImeEventId::ChangeDevice) {
                state->reported_device = event.param.device_type;
            }
            if (event.id == OrbisImeEventId::CandidateListStart) {
                state->candidate_count = 0;
                state->reported_candidate_list = true;
            } else if (event.id == OrbisImeEventId::CandidateWord) {
                ++state->candidate_count;
                event.param.candidate_word = queued.text.data();
            } else if (event.id == OrbisImeEventId::CandidateDone ||
                       event.id == OrbisImeEventId::CandidateCancel) {
                state->candidate_count = -1;
                state->reported_candidate_list = false;
            }
            const bool was_dispatching_caret = ui->dispatching_caret_move;
            ui->dispatching_caret_move = event.id == OrbisImeEventId::UpdateCaret;
            SCOPE_EXIT {
                ui->dispatching_caret_move = was_dispatching_caret;
            };
            draw_lock.unlock();
            callback(arg, &event);
            draw_lock.lock();
        }

        if (g_ime_state == state && application_active()) {
            DispatchQueuedImeKeyboard(handler, api_lock);
            if (g_ime_state == state) {
                overflow |= TakeImeKeyboardOverflow();
            }
        }
        return overflow ? Error::EVENT_OVERFLOW : Error::OK;
    }

    Error SetText(const char16_t* text, u32 length) {
        if (!text) {
            LOG_WARNING(Lib_Ime, "ImeHandler::SetText received null text pointer");
            return Error::INVALID_ADDRESS;
        }
        if (!g_ime_state) {
            LOG_ERROR(Lib_Ime, "ImeHandler::SetText called without active IME state");
            return Error::INTERNAL;
        }
        auto ui = g_ime_ui;
        std::scoped_lock lock(ui->draw_mutex);
        auto& state = *g_ime_state;
        const auto capacity = state.max_text_length + state.max_preedit_length + 1;
        if (!IsImeGuestMemory(state.text_buffer, capacity * sizeof(char16_t), true)) {
            return Error::INVALID_INPUT_TEXT_BUFFER;
        }
        state.SetText(text, length);
        std::copy(state.reported_text.begin(), state.reported_text.end(), state.text_buffer);
        state.text_buffer[state.reported_text.size()] = 0;
        {
            std::scoped_lock queue_lock(state.queue_mutex);
            state.lost_text_event = false;
        }
        ui->published_candidates.clear();
        ui->candidate_events_active = false;
        ui->text_select_mode = false;
        ui->text_select_anchor_utf16 = ui->text_select_focus_utf16 = g_ime_state->caret_index;
        ui->last_input_text.clear();
        ui->last_input_caret = -1;
        return Error::OK;
    }

    Error SelectCandidate(s32 index, bool confirm) {
        auto state = g_ime_state;
        auto ui = g_ime_ui;
        std::scoped_lock lock(ui->draw_mutex);
        if (state->candidate_count < 0) {
            return Error::INVALID_TIMING;
        }
        if (index < 0 || index >= state->candidate_count) {
            return Error::INVALID_PARAM;
        }
        return ui->SelectCandidate(index, confirm) ? Error::OK : Error::INVALID_PARAM;
    }

    Error SetCaret(const OrbisImeCaret* caret) {
        if (!caret) {
            LOG_WARNING(Lib_Ime, "ImeHandler::SetCaret received null caret pointer");
            return Error::INVALID_ADDRESS;
        }
        if (!g_ime_state) {
            LOG_ERROR(Lib_Ime, "ImeHandler::SetCaret called without active IME state");
            return Error::INTERNAL;
        }
        auto state = g_ime_state;
        auto ui = g_ime_ui;
        std::unique_lock lock(ui->draw_mutex);
        const auto old_selection_index = state->selection_index;
        const auto old_selection_length = state->selection_length;
        const bool moved = state->reported_caret_index != caret->index;
        state->caret_geometry = *caret;
        state->geometry_dirty = true;
        if (moved || ui->dispatching_caret_move) {
            ui->SetCaret(caret->index);
        } else {
            state->SetCaret(caret->index);
        }
        if (moved || old_selection_length != state->selection_length ||
            (state->selection_length != 0 && old_selection_index != state->selection_index)) {
            OrbisImeEvent event{};
            event.id = OrbisImeEventId::UpdateText;
            event.param.text.str = state->text_buffer;
            event.param.text.caret_index = state->reported_caret_index;
            event.param.text.area_num = 1;
            event.param.text.text_area[0].mode = OrbisImeTextAreaMode::Edit;
            if (state->selection_length != 0) {
                event.param.text.area_num = 2;
                event.param.text.text_area[1] = {OrbisImeTextAreaMode::Select,
                                                 state->selection_index,
                                                 static_cast<s32>(state->selection_length)};
            }
            if (state->reported_preedit) {
                event.param.text.text_area[event.param.text.area_num++] = *state->reported_preedit;
            }
            if (!WriteText(*state, state->reported_text)) {
                return Error::INVALID_INPUT_TEXT_BUFFER;
            }
            const auto callback = m_param.ime.handler;
            void* const arg = m_param.ime.arg;
            lock.unlock();
            callback(arg, &event);
        }
        return Error::OK;
    }

    Error GetPanelPosition(OrbisImePositionAndForm* position) {
        std::scoped_lock lock(g_ime_ui->draw_mutex);
        *position = g_ime_state->panel_layout;
        return Error::OK;
    }

    Error SetTextGeometry(OrbisImeTextAreaMode mode, const OrbisImeTextGeometry* geometry) {
        std::scoped_lock lock(g_ime_ui->draw_mutex);
        g_ime_state->text_geometry[static_cast<u32>(mode)] = *geometry;
        g_ime_state->geometry_dirty = true;
        return Error::OK;
    }

    OrbisImeEventHandler GetHandler() const {
        return m_param.ime.handler;
    }

    u32 GetImeOptionBits() const {
        return static_cast<u32>(m_param.ime.option);
    }

    u32 GetImeCurrentTextLength() const {
        auto ui = g_ime_ui;
        std::scoped_lock lock(ui->draw_mutex);
        return g_ime_state ? static_cast<u32>(g_ime_state->reported_text.size()) : 0U;
    }

private:
    static bool CanWriteText(const ImeState& state, std::u16string_view text) {
        return text.size() <= state.max_text_length + state.max_preedit_length &&
               IsImeGuestMemory(state.text_buffer, (text.size() + 1) * sizeof(char16_t), true);
    }

    static bool WriteText(const ImeState& state, std::u16string_view text) {
        if (!CanWriteText(state, text)) {
            return false;
        }
        std::copy(text.begin(), text.end(), state.text_buffer);
        state.text_buffer[text.size()] = 0;
        return true;
    }

    struct ImeParam {
        OrbisImeParam ime;
        OrbisImeParamExtended ime_ext;
    } m_param{};
};

static std::unique_ptr<ImeHandler> g_ime_handler;

int PS4_SYSV_ABI FinalizeImeModule() {
    LOG_ERROR(Lib_Ime, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI InitializeImeModule() {
    LOG_ERROR(Lib_Ime, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceImeCheckFilterText(char16_t* text, bool repair) {
    constexpr u32 filter_text_limit = 152;
    const auto length = ReadImeTextLength(text, filter_text_limit);
    if (!length) {
        return -3;
    }
    if (length == filter_text_limit) {
        if (!repair) {
            return -2;
        }
        if (!IsImeGuestMemory(text + filter_text_limit, sizeof(char16_t), true)) {
            return -3;
        }
        text[filter_text_limit] = 0;
    }
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceImeCheckRemoteEventParam(OrbisImeEvent* event, bool repair) {
    if (!IsImeGuestMemory(event, sizeof(*event))) {
        return -3;
    }
    if (event->id == OrbisImeEventId::UpdateText) {
        return sceImeCheckUpdateTextInfo(&event->param.text, repair);
    }
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceImeCheckUpdateTextInfo(OrbisImeEditText* text, bool repair) {
    if (!IsImeGuestMemory(text, sizeof(*text), repair)) {
        return -3;
    }
    u32 length = 0;
    if (text->str) {
        const auto text_length = ReadImeTextLength(text->str, ORBIS_IME_MAX_TEXT_LENGTH);
        if (!text_length) {
            return -3;
        }
        length = *text_length;
    }
    auto checked = *text;
    checked.area_num = std::min<u32>(checked.area_num, std::size(checked.text_area));
    bool changed = false;
    for (u32 i = 0; i < checked.area_num; ++i) {
        auto& area = checked.text_area[i];
        if (area.mode != OrbisImeTextAreaMode::Preedit &&
            area.mode != OrbisImeTextAreaMode::Select) {
            continue;
        }
        if (area.index > length || area.length < 0 ||
            static_cast<u32>(area.length) > length - area.index) {
            if (!repair) {
                return -3;
            }
            area.index = 0;
            area.length = 0;
            changed = true;
        }
    }
    if (checked.caret_index > length) {
        if (!repair) {
            return -3;
        }
        checked.caret_index = length;
        changed = true;
    }
    if (repair && changed) {
        *text = checked;
    }
    return ORBIS_OK;
}

Error PS4_SYSV_ABI sceImeClose() {
    std::scoped_lock api_lock(g_ime_api_mutex);
    LOG_DEBUG(Lib_Ime, "called");

    if (!g_ime_handler) {
        LOG_ERROR(Lib_Ime, "No IME handler is open");
        return Error::NOT_OPENED;
    }

    g_ime_ui->Close();
    ConfigureImeKeyboard(false);
    g_ime_handler.reset();
    g_ime_ui.reset();
    g_ime_state.reset();
    SaveImeKeyboardPreference();
    ReleaseImeFrontend(ImeFrontend::Ime);

    LOG_DEBUG(Lib_Ime, "IME closed successfully");
    return Error::OK;
}

int PS4_SYSV_ABI sceImeConfigGet() {
    LOG_ERROR(Lib_Ime, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceImeConfigSet() {
    LOG_ERROR(Lib_Ime, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceImeConfirmCandidate(s32 index) {
    std::scoped_lock api_lock(g_ime_api_mutex);
    LOG_TRACE(Lib_Ime, "index={}", index);
    if (!g_ime_handler) {
        return static_cast<int>(Error::NOT_OPENED);
    }
    return static_cast<int>(g_ime_handler->SelectCandidate(index, true));
}

int PS4_SYSV_ABI sceImeDicAddWord() {
    LOG_ERROR(Lib_Ime, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceImeDicDeleteLearnDics() {
    LOG_ERROR(Lib_Ime, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceImeDicDeleteUserDics() {
    LOG_ERROR(Lib_Ime, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceImeDicDeleteWord() {
    LOG_ERROR(Lib_Ime, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceImeDicGetWords() {
    LOG_ERROR(Lib_Ime, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceImeDicReplaceWord() {
    LOG_ERROR(Lib_Ime, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceImeDisableController() {
    std::scoped_lock lock(g_ime_api_mutex);
    if (!g_ime_handler) {
        return static_cast<int>(Error::NOT_OPENED);
    }
    g_ime_ui->DisableController();
    return static_cast<int>(Error::OK);
}

int PS4_SYSV_ABI sceImeFilterText() {
    LOG_ERROR(Lib_Ime, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceImeForTestFunction() {
    LOG_ERROR(Lib_Ime, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceImeGetPanelPositionAndForm(OrbisImePositionAndForm* posForm) {
    std::scoped_lock lock(g_ime_api_mutex);
    if (!g_ime_handler) {
        return static_cast<int>(Error::NOT_OPENED);
    }
    if (!IsImeGuestMemory(posForm, sizeof(*posForm), true)) {
        return static_cast<int>(Error::INVALID_ADDRESS);
    }
    return static_cast<int>(g_ime_handler->GetPanelPosition(posForm));
}

Error PS4_SYSV_ABI sceImeGetPanelSize(const OrbisImeParam* param, u32* width, u32* height) {
    if (!IsImeGuestMemory(param, sizeof(*param)) ||
        !IsImeGuestMemory(width, sizeof(*width), true) ||
        !IsImeGuestMemory(height, sizeof(*height), true)) {
        return Error::INVALID_ADDRESS;
    }
    return GetImePanelSize(*param, *width, *height);
}

Error GetImePanelSize(const OrbisImeParam& param, u32& width, u32& height) {
    if (static_cast<u32>(param.type) > static_cast<u32>(OrbisImeType::Number)) {
        return Error::INVALID_TYPE;
    }

    const u32 option = static_cast<u32>(param.option);
    if (HasInvalidImeOption(option)) {
        return Error::INVALID_OPTION;
    }

    const u32 sdk = GetCompiledSdkVersion();
    if (param.type == OrbisImeType::Number) {
        width = 0x172U;
        height = (sdk > 0x16fffffU) ? 0x192U : 0x170U;
    } else if (param.type == OrbisImeType::BasicLatin || (option & 0xc0000004U) == 4U) {
        width = 0x319U;
        height = (sdk > 0x16fffffU) ? 0x198U : 0x170U;
    } else {
        width = 0x319U;
        height = 0x198U;
    }

    if ((option & static_cast<u32>(OrbisImeOption::USE_OVER_2K_COORDINATES)) != 0) {
        width <<= 1;
        height <<= 1;
    }
    return Error::OK;
}

int PS4_SYSV_ABI sceImeKeyboardOpenInternal() {
    LOG_ERROR(Lib_Ime, "(STUBBED) called");
    return ORBIS_OK;
}

Error PS4_SYSV_ABI sceImeOpen(const OrbisImeParam* param, const OrbisImeParamExtended* extended) {
    std::scoped_lock api_lock(g_ime_api_mutex);
    LOG_INFO(Lib_Ime, "called");

    if (g_ime_handler) {
        LOG_ERROR(Lib_Ime, "IME handler is already open");
        return Error::BUSY;
    }

    if (!IsImeGuestMemory(param, sizeof(*param))) {
        LOG_ERROR(Lib_Ime, "Invalid param address");
        return Error::INVALID_ADDRESS;
    } else {
        // LOG_DEBUG values for debugging purposes
        LOG_DEBUG(Lib_Ime, "param->user_id: {}", param->user_id);
        LOG_DEBUG(Lib_Ime, "param->type: {}", static_cast<u32>(param->type));
        LOG_DEBUG(Lib_Ime, "param->supported_languages: {:064b}",
                  static_cast<u64>(param->supported_languages));
        LOG_DEBUG(Lib_Ime, "param->enter_label: {}", static_cast<u32>(param->enter_label));
        LOG_DEBUG(Lib_Ime, "param->input_method: {}", static_cast<u32>(param->input_method));
        LOG_DEBUG(Lib_Ime, "param->filter: {:p}", reinterpret_cast<void*>(param->filter));
        LOG_DEBUG(Lib_Ime, "param->option: {:032b}", static_cast<u32>(param->option));
        LOG_DEBUG(Lib_Ime, "param->maxTextLength: {}", param->maxTextLength);
        LOG_DEBUG(Lib_Ime, "param->inputTextBuffer: {:p}",
                  static_cast<const void*>(param->inputTextBuffer));
        LOG_DEBUG(Lib_Ime, "param->posx: {}", param->posx);
        LOG_DEBUG(Lib_Ime, "param->posy: {}", param->posy);
        LOG_DEBUG(Lib_Ime, "param->horizontal_alignment: {}",
                  static_cast<u32>(param->horizontal_alignment));
        LOG_DEBUG(Lib_Ime, "param->vertical_alignment: {}",
                  static_cast<u32>(param->vertical_alignment));
        LOG_DEBUG(Lib_Ime, "param->work: {:p}", param->work);
        LOG_DEBUG(Lib_Ime, "param->arg: {:p}", param->arg);
        LOG_DEBUG(Lib_Ime, "  param->handler: 0x{:X}",
                  static_cast<u64>(reinterpret_cast<uintptr_t>(param->handler)));
    }

    if (!extended) {
        LOG_DEBUG(Lib_Ime, "Not used extended: NULL");
    } else {
        if (!IsImeGuestMemory(extended, sizeof(*extended))) {
            return Error::INVALID_ADDRESS;
        }
        LOG_DEBUG(Lib_Ime, "extended->option: {:032b}", static_cast<u32>(extended->option));
        LOG_DEBUG(Lib_Ime, "extended->color_base: {{{},{},{},{}}}", extended->color_base.r,
                  extended->color_base.g, extended->color_base.b, extended->color_base.a);
        LOG_DEBUG(Lib_Ime, "extended->color_line: {{{},{},{},{}}}", extended->color_line.r,
                  extended->color_line.g, extended->color_line.b, extended->color_line.a);
        LOG_DEBUG(Lib_Ime, "extended->color_text_field: {{{},{},{},{}}}",
                  extended->color_text_field.r, extended->color_text_field.g,
                  extended->color_text_field.b, extended->color_text_field.a);
        LOG_DEBUG(Lib_Ime, "extended->color_preedit: {{{},{},{},{}}}", extended->color_preedit.r,
                  extended->color_preedit.g, extended->color_preedit.b, extended->color_preedit.a);
        LOG_DEBUG(Lib_Ime, "extended->color_button_default: {{{},{},{},{}}}",
                  extended->color_button_default.r, extended->color_button_default.g,
                  extended->color_button_default.b, extended->color_button_default.a);
        LOG_DEBUG(Lib_Ime, "extended->color_button_function: {{{},{},{},{}}}",
                  extended->color_button_function.r, extended->color_button_function.g,
                  extended->color_button_function.b, extended->color_button_function.a);
        LOG_DEBUG(Lib_Ime, "extended->color_button_symbol: {{{},{},{},{}}}",
                  extended->color_button_symbol.r, extended->color_button_symbol.g,
                  extended->color_button_symbol.b, extended->color_button_symbol.a);
        LOG_DEBUG(Lib_Ime, "extended->color_text: {{{},{},{},{}}}", extended->color_text.r,
                  extended->color_text.g, extended->color_text.b, extended->color_text.a);
        LOG_DEBUG(Lib_Ime, "extended->color_special: {{{},{},{},{}}}", extended->color_special.r,
                  extended->color_special.g, extended->color_special.b, extended->color_special.a);
        LOG_DEBUG(Lib_Ime, "extended->priority: {}", static_cast<u32>(extended->priority));
        LOG_DEBUG(Lib_Ime, "extended->additional_dictionary_path: {:p}",
                  static_cast<const void*>(extended->additional_dictionary_path));
        LOG_DEBUG(Lib_Ime, "extended->ext_keyboard_filter: {:p}",
                  reinterpret_cast<void*>(extended->ext_keyboard_filter));
        LOG_DEBUG(Lib_Ime, "extended->disable_device: {:032b}",
                  static_cast<u32>(extended->disable_device));
        LOG_DEBUG(Lib_Ime, "extended->ext_keyboard_mode: {}", extended->ext_keyboard_mode);
    }

    if (!IsValidImeUserId(param->user_id)) {
        LOG_ERROR(Lib_Ime, "Invalid user_id: {}", static_cast<u32>(param->user_id));
        return Error::INVALID_USER_ID;
    }

    if (static_cast<u32>(param->type) > static_cast<u32>(OrbisImeType::Number)) {
        LOG_ERROR(Lib_Ime, "Invalid type: {}", static_cast<u32>(param->type));
        return Error::INVALID_TYPE;
    }

    const u64 lang_mask = GetImeLanguageMask();
    if ((~lang_mask & static_cast<u64>(param->supported_languages)) != 0) {
        LOG_ERROR(Lib_Ime,
                  "Invalid supported_languages\n"
                  "supported_languages: {:064b}\n"
                  "valid_mask:          {:064b}",
                  static_cast<u64>(param->supported_languages), lang_mask);
        return Error::INVALID_SUPPORTED_LANGUAGES;
    }

    if (static_cast<u32>(param->enter_label) > static_cast<u32>(OrbisImeEnterLabel::Go)) {
        LOG_ERROR(Lib_Ime, "Invalid enter_label: {}", static_cast<u32>(param->enter_label));
        return Error::INVALID_ENTER_LABEL;
    }

    if (param->input_method != OrbisImeInputMethod::Default) {
        LOG_ERROR(Lib_Ime, "Invalid input_method: {}", static_cast<u32>(param->input_method));
        return Error::INVALID_INPUT_METHOD;
    }

    const u32 option = static_cast<u32>(param->option);
    if (HasInvalidImeOption(option)) {
        LOG_ERROR(Lib_Ime, "option has invalid bits set (0x{:X}), mask=(0x{:X})", option,
                  GetImeOptionMask());
        return Error::INVALID_OPTION;
    }

    const bool multiline = True(param->option & OrbisImeOption::MULTILINE);
    const bool password = True(param->option & OrbisImeOption::PASSWORD);
    if (multiline && password) {
        LOG_ERROR(Lib_Ime, "Invalid option combination: MULTILINE + PASSWORD");
        return Error::INVALID_PARAM;
    }
    if (multiline && param->type != OrbisImeType::Default &&
        param->type != OrbisImeType::BasicLatin) {
        LOG_ERROR(Lib_Ime, "MULTILINE requires type Default or BasicLatin, got {}",
                  static_cast<u32>(param->type));
        return Error::INVALID_PARAM;
    }
    if (password && param->type != OrbisImeType::BasicLatin &&
        param->type != OrbisImeType::Number) {
        LOG_ERROR(Lib_Ime, "PASSWORD requires type BasicLatin or Number, got {}",
                  static_cast<u32>(param->type));
        return Error::INVALID_PARAM;
    }

    if (param->maxTextLength == 0 || param->maxTextLength > ORBIS_IME_MAX_TEXT_LENGTH) {
        LOG_ERROR(Lib_Ime, "Invalid maxTextLength: {}", param->maxTextLength);
        return Error::INVALID_MAX_TEXT_LENGTH;
    }

    if (reinterpret_cast<VAddr>(param->inputTextBuffer) % alignof(char16_t) != 0 ||
        !IsImeGuestMemory(param->inputTextBuffer, ImeTextCapacity(*param) * sizeof(char16_t),
                          true)) {
        LOG_ERROR(Lib_Ime, "Invalid inputTextBuffer range");
        return Error::INVALID_INPUT_TEXT_BUFFER;
    }

    const u32 sdk = GetCompiledSdkVersion();
    float maxWidth = 1920.0f;
    float maxHeight = 1080.0f;
    if (sdk >= 0x1500000) {
        const bool use_high_res = True(param->option & OrbisImeOption::USE_OVER_2K_COORDINATES);
        maxWidth = use_high_res ? 3840.0f : 1920.0f;
        maxHeight = use_high_res ? 2160.0f : 1080.0f;
    }

    if (!std::isfinite(param->posx) || param->posx < 0.0f || param->posx >= maxWidth) {
        LOG_ERROR(Lib_Ime, "Invalid posx: {}, range: 0.0 - {}", param->posx, maxWidth);
        return Error::INVALID_POSX;
    }
    if (!std::isfinite(param->posy) || param->posy < 0.0f || param->posy >= maxHeight) {
        LOG_ERROR(Lib_Ime, "Invalid posy: {}, range: 0.0 - {}", param->posy, maxHeight);
        return Error::INVALID_POSY;
    }

    if (static_cast<u32>(param->horizontal_alignment) > 2U) {
        LOG_ERROR(Lib_Ime, "Invalid horizontal_alignment: {}",
                  static_cast<u32>(param->horizontal_alignment));
        return Error::INVALID_HORIZONTALIGNMENT;
    }
    if (static_cast<u32>(param->vertical_alignment) > 2U) {
        LOG_ERROR(Lib_Ime, "Invalid vertical_alignment: {}",
                  static_cast<u32>(param->vertical_alignment));
        return Error::INVALID_VERTICALALIGNMENT;
    }

    if (extended) {
        if (static_cast<u32>(extended->priority) >
            static_cast<u32>(OrbisImePanelPriority::Accent)) {
            LOG_ERROR(Lib_Ime, "Invalid extended->priority: {}",
                      static_cast<u32>(extended->priority));
            return Error::INVALID_EXTENDED;
        }

        const u32 ext_option_value = static_cast<u32>(extended->option);
        if (!IsValidImeExtOption(ext_option_value)) {
            LOG_ERROR(Lib_Ime,
                      "Invalid extended->option\n"
                      "option: {:032b}\n"
                      "sdk: 0x{:X}",
                      ext_option_value, sdk);
            return Error::INVALID_EXTENDED;
        }

        if ((extended->ext_keyboard_mode & 0xe3fffffcU) != 0) {
            LOG_ERROR(Lib_Ime, "Invalid extended->ext_keyboard_mode: 0x{:X}",
                      extended->ext_keyboard_mode);
            return Error::INVALID_EXTENDED;
        }

        for (size_t i = 0; i < sizeof(extended->reserved); ++i) {
            if (extended->reserved[i] != 0) {
                LOG_ERROR(Lib_Ime, "Invalid extended->reserved: not zeroed");
                return Error::INVALID_EXTENDED;
            }
        }

        const u32 disable_device = static_cast<u32>(extended->disable_device);
        if (sdk < 0x1560000) {
            if (extended->ext_keyboard_filter != nullptr || disable_device != 0 ||
                extended->ext_keyboard_mode != 0) {
                LOG_ERROR(Lib_Ime, "Invalid extended fields for SDK < 0x1560000");
                return Error::INVALID_EXTENDED;
            }
        } else if (disable_device > 7U) {
            LOG_ERROR(Lib_Ime, "Invalid extended->disable_device: {}", disable_device);
            return Error::INVALID_EXTENDED;
        }
    }

    if (!IsImeGuestMemory(param->work, ImeWorkSize, true)) {
        LOG_ERROR(Lib_Ime, "Invalid work buffer range");
        return Error::INVALID_WORK;
    }
    if ((reinterpret_cast<uintptr_t>(param->work) & 0x3U) != 0) {
        LOG_ERROR(Lib_Ime, "Invalid work alignment: {:p}", param->work);
        return Error::INVALID_WORK;
    }

    if (!param->handler) {
        LOG_ERROR(Lib_Ime, "Invalid handler: NULL");
        return Error::INVALID_HANDLER;
    }

    for (size_t i = 0; i < sizeof(param->reserved); ++i) {
        if (param->reserved[i] != 0) {
            LOG_ERROR(Lib_Ime, "Invalid reserved: not zeroed");
            return Error::INVALID_RESERVED;
        }
    }

    if (HasInvalidWorkOverlap(param)) {
        LOG_ERROR(Lib_Ime, "Invalid overlap between inputTextBuffer and work");
        return Error::INVALID_PARAM;
    }

    if (!IsValidImeText(param->inputTextBuffer, param->maxTextLength, multiline, sdk)) {
        LOG_ERROR(Lib_Ime, "Invalid initial inputTextBuffer content");
        return Error::INVALID_TEXT;
    }

    const auto activity = SystemService::GetApplicationActivity();
    if (activity.background || !TryAcquireImeFrontend(ImeFrontend::Ime)) {
        return Error::NOT_ACTIVE;
    }

    const OrbisImeParam param_copy = *param;
    const auto extended_copy = extended ? std::optional{*extended} : std::nullopt;
    const auto* ext = extended_copy ? &*extended_copy : nullptr;
    std::memset(param_copy.work, 0, ImeWorkSize);

    g_ime_handler = std::make_unique<ImeHandler>(&param_copy, ext, activity.deactivations);
    if (!g_ime_handler) {
        LOG_ERROR(Lib_Ime, "Failed to create IME handler");
        ReleaseImeFrontend(ImeFrontend::Ime);
        return Error::NO_MEMORY; // or Error::INTERNAL
    }

    ConfigureImeKeyboard(true, param_copy.user_id, ext, param_copy.option, param_copy.handler,
                         activity.deactivations);
    ImGui::Layer::AddLayer(g_ime_ui);
    LOG_DEBUG(Lib_Ime, "IME handler created successfully");
    return Error::OK;
}

int PS4_SYSV_ABI sceImeOpenInternal() {
    LOG_ERROR(Lib_Ime, "(STUBBED) called");
    return ORBIS_OK;
}

void PS4_SYSV_ABI sceImeParamInit(OrbisImeParam* param) {
    LOG_INFO(Lib_Ime, "called");

    if (!IsImeGuestMemory(param, sizeof(*param), true)) {
        return;
    }

    memset(param, 0, sizeof(OrbisImeParam));
    param->user_id = Libraries::UserService::ORBIS_USER_SERVICE_USER_ID_INVALID;
}

int PS4_SYSV_ABI sceImeSetCandidateIndex(s32 index) {
    std::scoped_lock api_lock(g_ime_api_mutex);
    LOG_TRACE(Lib_Ime, "index={}", index);
    if (!g_ime_handler) {
        return static_cast<int>(Error::NOT_OPENED);
    }
    return static_cast<int>(g_ime_handler->SelectCandidate(index, false));
}

Error PS4_SYSV_ABI sceImeSetCaret(const OrbisImeCaret* caret) {
    std::scoped_lock api_lock(g_ime_api_mutex);
    LOG_TRACE(Lib_Ime, "called");

    if (!g_ime_handler) {
        return Error::NOT_OPENED;
    }
    const u32 sdk = GetCompiledSdkVersion();
    if (!IsImeGuestMemory(caret, sizeof(*caret))) {
        return (sdk < 0x1500000U) ? Error::INVALID_PARAM : Error::INVALID_ADDRESS;
    }
    if (!std::isfinite(caret->x) || !std::isfinite(caret->y) ||
        caret->index > g_ime_handler->GetImeCurrentTextLength()) {
        return Error::INVALID_PARAM;
    }

    return g_ime_handler->SetCaret(caret);
}

Error PS4_SYSV_ABI sceImeSetText(const char16_t* text, u32 length) {
    std::scoped_lock api_lock(g_ime_api_mutex);
    LOG_TRACE(Lib_Ime, "called");

    if (!g_ime_handler) {
        LOG_ERROR(Lib_Ime, "IME handler not opened");
        return Error::NOT_OPENED;
    }
    if (!text) {
        LOG_ERROR(Lib_Ime, "Invalid text pointer: NULL");
        return Error::INVALID_ADDRESS;
    }

    const u32 sdk = GetCompiledSdkVersion();
    if (sdk < 0x1560000U && length == 0) {
        return Error::INVALID_PARAM;
    }
    u32 checked_length = 0;
    if (length != 0) {
        const auto text_length = ReadImeTextLength(text, length);
        if (!text_length) {
            return Error::INVALID_ADDRESS;
        }
        checked_length = *text_length;
        const bool multiline =
            (g_ime_handler->GetImeOptionBits() & static_cast<u32>(OrbisImeOption::MULTILINE)) != 0;
        if (!IsValidImeText(text, checked_length, multiline, sdk)) {
            return Error::INVALID_TEXT;
        }
    }

    return g_ime_handler->SetText(text, checked_length);
}

int PS4_SYSV_ABI sceImeSetTextGeometry(OrbisImeTextAreaMode mode,
                                       const OrbisImeTextGeometry* geometry) {
    std::scoped_lock api_lock(g_ime_api_mutex);
    if (!g_ime_handler) {
        return static_cast<int>(Error::NOT_OPENED);
    }
    if (!IsImeGuestMemory(geometry, sizeof(*geometry))) {
        return static_cast<int>(Error::INVALID_ADDRESS);
    }

    const float x = geometry->x;
    const float y = geometry->y;
    if (!std::isfinite(x) || !std::isfinite(y) || x < 0.0f || x >= 1920.0f || y < 0.0f ||
        y >= 1080.0f) {
        return static_cast<int>(Error::INVALID_PARAM);
    }

    if (mode != OrbisImeTextAreaMode::Select && mode != OrbisImeTextAreaMode::Preedit) {
        return static_cast<int>(Error::INVALID_PARAM);
    }

    return static_cast<int>(g_ime_handler->SetTextGeometry(mode, geometry));
}

Error PS4_SYSV_ABI sceImeUpdate(OrbisImeEventHandler handler) {
    std::unique_lock api_lock(g_ime_api_mutex);
    const bool keyboard = HasImeKeyboardHandler(handler);
    if (!g_ime_handler && !keyboard) {
        return Error::NOT_OPENED;
    }
    if (g_ime_handler && handler == g_ime_handler->GetHandler()) {
        return g_ime_handler->Update(handler, api_lock);
    }
    if (keyboard) {
        return DispatchImeKeyboard(handler, g_rtc, api_lock);
    }
    return GetCompiledSdkVersion() < 0x1500000U ? Error::OK : Error::NOT_OPENED;
}

int PS4_SYSV_ABI sceImeVshClearPreedit() {
    LOG_ERROR(Lib_Ime, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceImeVshClose() {
    LOG_ERROR(Lib_Ime, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceImeVshConfirmPreedit() {
    LOG_ERROR(Lib_Ime, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceImeVshDisableController() {
    LOG_ERROR(Lib_Ime, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceImeVshGetPanelPositionAndForm() {
    LOG_ERROR(Lib_Ime, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceImeVshInformConfirmdString() {
    LOG_ERROR(Lib_Ime, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceImeVshInformConfirmdString2() {
    LOG_ERROR(Lib_Ime, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceImeVshOpen() {
    LOG_ERROR(Lib_Ime, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceImeVshSendTextInfo() {
    LOG_ERROR(Lib_Ime, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceImeVshSetCaretGeometry() {
    LOG_ERROR(Lib_Ime, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceImeVshSetCaretIndexInPreedit() {
    LOG_ERROR(Lib_Ime, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceImeVshSetPanelPosition() {
    LOG_ERROR(Lib_Ime, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceImeVshSetParam() {
    LOG_ERROR(Lib_Ime, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceImeVshSetPreeditGeometry() {
    LOG_ERROR(Lib_Ime, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceImeVshSetSelectGeometry() {
    LOG_ERROR(Lib_Ime, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceImeVshSetSelectionText() {
    LOG_ERROR(Lib_Ime, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceImeVshUpdate() {
    LOG_ERROR(Lib_Ime, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceImeVshUpdateContext() {
    LOG_ERROR(Lib_Ime, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceImeVshUpdateContext2() {
    LOG_ERROR(Lib_Ime, "(STUBBED) called");
    return ORBIS_OK;
}

void RegisterLib(HleModuleDefinition& module) {
    g_libkernel = &module.AddImports<LibkernelImports>("libkernel", "libkernel", 1);
    g_rtc = &module.AddImports<RtcImports>("libSceRtc", "libSceRtc", 1);

    auto& lib = module.AddLibrary("libSceIme", 1, "libSceIme");
    lib.Export<&FinalizeImeModule>("mN+ZoSN-8hQ");
    lib.Export<&InitializeImeModule>("uTW+63goeJs");
    lib.Export<&sceImeCheckFilterText>("Lf3DeGWC6xg");
    lib.Export<&sceImeCheckRemoteEventParam>("zHuMUGb-AQI");
    lib.Export<&sceImeCheckUpdateTextInfo>("OTb0Mg+1i1k");
    lib.Export<&sceImeClose>("TmVP8LzcFcY");
    lib.Export<&sceImeConfigGet>("Ho5NVQzpKHo");
    lib.Export<&sceImeConfigSet>("P5dPeiLwm-M");
    lib.Export<&sceImeConfirmCandidate>("tKLmVIUkpyM");
    lib.Export<&sceImeDicAddWord>("NYDsL9a0oEo");
    lib.Export<&sceImeDicDeleteLearnDics>("l01GKoyiQrY");
    lib.Export<&sceImeDicDeleteUserDics>("E2OcGgi-FPY");
    lib.Export<&sceImeDicDeleteWord>("JAiMBkOTYKI");
    lib.Export<&sceImeDicGetWords>("JoPdCUXOzMU");
    lib.Export<&sceImeDicReplaceWord>("FuEl46uHDyo");
    lib.Export<&sceImeDisableController>("E+f1n8e8DAw");
    lib.Export<&sceImeFilterText>("evjOsE18yuI");
    lib.Export<&sceImeForTestFunction>("wVkehxutK-U");
    lib.Export<&sceImeGetPanelPositionAndForm>("T6FYjZXG93o");
    lib.Export<&sceImeGetPanelSize>("ziPDcIjO0Vk");
    lib.Export<&sceImeKeyboardClose>("PMVehSlfZ94");
    lib.Export<&sceImeKeyboardGetInfo>("VkqLPArfFdc");
    lib.Export<&sceImeKeyboardGetResourceId>("dKadqZFgKKQ");
    lib.Export<&sceImeKeyboardOpen>("eaFXjfJv3xs");
    lib.Export<&sceImeKeyboardOpenInternal>("oYkJlMK51SA");
    lib.Export<&sceImeKeyboardSetMode>("ua+13Hk9kKs");
    lib.Export<&sceImeKeyboardUpdate>("3Hx2Uw9xnv8");
    lib.Export<&sceImeOpen>("RPydv-Jr1bc");
    lib.Export<&sceImeOpenInternal>("16UI54cWRQk");
    lib.Export<&sceImeParamInit>("WmYDzdC4EHI");
    lib.Export<&sceImeSetCandidateIndex>("TQaogSaqkEk");
    lib.Export<&sceImeSetCaret>("WLxUN2WMim8");
    lib.Export<&sceImeSetText>("ieCNrVrzKd4");
    lib.Export<&sceImeSetTextGeometry>("TXYHFRuL8UY");
    lib.Export<&sceImeUpdate>("-4GCfYdNF1s");
    lib.Export<&sceImeVshClearPreedit>("oOwl47ouxoM");
    lib.Export<&sceImeVshClose>("gtoTsGM9vEY");
    lib.Export<&sceImeVshConfirmPreedit>("wTKF4mUlSew");
    lib.Export<&sceImeVshDisableController>("rM-1hkuOhh0");
    lib.Export<&sceImeVshGetPanelPositionAndForm>("42xMaQ+GLeQ");
    lib.Export<&sceImeVshInformConfirmdString>("ZmmV6iukhyo");
    lib.Export<&sceImeVshInformConfirmdString2>("EQBusz6Uhp8");
    lib.Export<&sceImeVshOpen>("LBicRa-hj3A");
    lib.Export<&sceImeVshSendTextInfo>("-IAOwd2nO7g");
    lib.Export<&sceImeVshSetCaretGeometry>("qDagOjvJdNk");
    lib.Export<&sceImeVshSetCaretIndexInPreedit>("tNOlmxee-Nk");
    lib.Export<&sceImeVshSetPanelPosition>("rASXozKkQ9g");
    lib.Export<&sceImeVshSetParam>("idvMaIu5H+k");
    lib.Export<&sceImeVshSetPreeditGeometry>("ga5GOgThbjo");
    lib.Export<&sceImeVshSetSelectGeometry>("RuSca8rS6yA");
    lib.Export<&sceImeVshSetSelectionText>("J7COZrgSFRA");
    lib.Export<&sceImeVshUpdate>("WqAayyok5p0");
    lib.Export<&sceImeVshUpdateContext>("O7Fdd+Oc-qQ");
    lib.Export<&sceImeVshUpdateContext2>("fwcPR7+7Rks");
};

} // namespace Libraries::Ime
