// SPDX-FileCopyrightText: Copyright 2024-2027 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <unordered_set>
#include <utility>

#include <SDL3/SDL.h>

#include "common/logging/log.h"
#include "core/emulator_settings.h"
#include "core/libraries/kernel/kernel.h"
#include "core/libraries/kernel/time.h"
#include "core/libraries/system/notification_ui.h"
#include "core/libraries/system/userservice.h"
#include "core/user_settings.h"
#include "imgui/renderer/imgui_core.h"
#include "input/controller.h"

namespace Input {

using Libraries::Pad::OrbisPadButtonDataOffset;

namespace {

void CalculateOrientation(const Libraries::Pad::OrbisFVector3& angular_velocity, float delta_time,
                          const Libraries::Pad::OrbisFQuaternion& last_orientation,
                          Libraries::Pad::OrbisFQuaternion& orientation) {
    if (delta_time > 1.0f) {
        orientation = last_orientation;
        return;
    }
    Libraries::Pad::OrbisFQuaternion q = last_orientation;
    const Libraries::Pad::OrbisFQuaternion omega = {angular_velocity.x, angular_velocity.y,
                                                    angular_velocity.z, 0.0f};

    const Libraries::Pad::OrbisFQuaternion q_omega = {
        q.w * omega.x + q.x * omega.w + q.y * omega.z - q.z * omega.y,
        q.w * omega.y + q.y * omega.w + q.z * omega.x - q.x * omega.z,
        q.w * omega.z + q.z * omega.w + q.x * omega.y - q.y * omega.x,
        q.w * omega.w - q.x * omega.x - q.y * omega.y - q.z * omega.z};

    const Libraries::Pad::OrbisFQuaternion q_dot = {0.5f * q_omega.x, 0.5f * q_omega.y,
                                                    0.5f * q_omega.z, 0.5f * q_omega.w};

    q.x += q_dot.x * delta_time;
    q.y += q_dot.y * delta_time;
    q.z += q_dot.z * delta_time;
    q.w += q_dot.w * delta_time;

    const float norm = std::sqrt(q.x * q.x + q.y * q.y + q.z * q.z + q.w * q.w);
    q.x /= norm;
    q.y /= norm;
    q.z /= norm;
    q.w /= norm;
    orientation = q;
}

} // namespace

GameController::GameController() : m_states_queue(64) {}

State GameController::ReadState() {
    std::lock_guard lock{m_state_mutex};
    return m_state;
}

int GameController::ReadStates(State* states, int states_num) {
    std::lock_guard lock{m_state_mutex};
    if (states_num <= 0) {
        return 0;
    }

    if (!m_state.connected) {
        states[0] = m_state;
        return 1;
    }

    if (states_num == 1) {
        // Retained history can make a later multi-sample read return up to 64 stale reports, so
        // mixed single- and multi-sample reads require dedicated tests.
        states[0] = GuestStateLocked();
        return 1;
    }

    int read_count = 0;
    while (read_count < states_num) {
        auto state = m_states_queue.Pop();
        if (!state) {
            break;
        }
        states[read_count++] = std::move(*state);
    }
    return read_count;
}

void GameController::ConsumeButtonsForGuest(OrbisPadButtonDataOffset buttons) {
    std::lock_guard lock{m_state_mutex};
    m_guest_consumed_buttons |= m_state.buttonsState & buttons;
    if (True(buttons & OrbisPadButtonDataOffset::R2)) {
        m_guest_consumed_right_trigger |=
            True(m_state.buttonsState & OrbisPadButtonDataOffset::R2) ||
            m_state.axes[std::to_underlying(Axis::TriggerRight)] != 0;
    }
}

void GameController::Button(OrbisPadButtonDataOffset button, bool is_pressed) {
    std::lock_guard lock{m_state_mutex};
    m_state.OnButton(button, is_pressed);
    if (!is_pressed) {
        m_guest_consumed_buttons &= ~button;
    }
    PushStateLocked();
}

void GameController::Axis(Input::Axis axis, int value, bool smooth) {
    std::lock_guard lock{m_state_mutex};
    const u64 timestamp = Core::GetGuestProcessTime();
    m_state.OnAxis(axis, value, timestamp, smooth);
    PushStateLocked(timestamp);
}

void GameController::UpdateGyro(const float gyro[3]) {
    std::lock_guard lock{m_state_mutex};
    std::memcpy(gyro_buf, gyro, sizeof(gyro_buf));
}

void GameController::UpdateAcceleration(const float acceleration[3]) {
    std::lock_guard lock{m_state_mutex};
    std::memcpy(accel_buf, acceleration, sizeof(accel_buf));
}

void GameController::PollState() {
    std::lock_guard lock{m_state_mutex};
    PushStateLocked();
}

void GameController::ResetOrientation() {
    std::lock_guard lock{m_state_mutex};
    m_state.orientation = {0.0f, 0.0f, 0.0f, 1.0f};
    m_last_orientation_update = 0;
    PushStateLocked();
}

void GameController::SetTouchpadState(int touch_index, bool touch_down, float x, float y) {
    if (touch_index < 0 || touch_index >= 2) {
        return;
    }

    std::lock_guard lock{m_state_mutex};
    const u64 timestamp = Core::GetGuestProcessTime();
    const bool was_pressed = m_state.touchpad[0].state || m_state.touchpad[1].state;
    auto& touch = m_state.touchpad[touch_index];
    if (touch_down && !touch.state) {
        touch.ID = m_next_touch_id;
        m_next_touch_id = m_next_touch_id == 127 ? 1 : m_next_touch_id + 1;
    }
    m_state.OnTouchpad(touch_index, touch_down, x, y);
    const bool is_pressed = m_state.touchpad[0].state || m_state.touchpad[1].state;
    if (!was_pressed && is_pressed) {
        m_touch_down_timestamp = timestamp;
    } else if (was_pressed && !is_pressed) {
        m_touch_down_timestamp = 0;
    }
    PushStateLocked(timestamp);
}

void GameController::ConnectController(SDL_Gamepad* pad) {
    std::lock_guard lock{m_state_mutex};
    m_sdl_gamepad = pad;
    if (override_colour) {
        SetLightBarRGB({});
    }
    m_states_queue.Clear();
    if (!m_state.connected) {
        ++m_state.connected_count;
        if (m_state.connected_count == 0) {
            m_state.connected_count = 1;
        }
    }
    m_state.connected = true;
    m_last_orientation_update = 0;
    PushStateLocked();
}

void GameController::DisconnectController() {
    std::lock_guard lock{m_state_mutex};
    m_states_queue.Clear();
    m_sdl_gamepad = nullptr;

    const u8 connected_count = m_state.connected_count;
    m_state = {};
    m_guest_consumed_buttons = {};
    m_guest_consumed_right_trigger = false;
    m_state.connected_count = connected_count;
    std::fill(gyro_buf, gyro_buf + 3, 0.0f);
    std::fill(accel_buf, accel_buf + 3, 0.0f);
    accel_buf[1] = 9.81f;
    m_next_touch_id = 1;
    m_touch_down_timestamp = 0;
    m_state.connected = false;
    m_last_orientation_update = 0;
    PushStateLocked();
}

void GameController::UpdateOrientationLocked(u64 timestamp) {
    if (m_last_orientation_update == 0 || timestamp <= m_last_orientation_update) {
        m_last_orientation_update = timestamp;
        return;
    }
    const float delta_time =
        static_cast<float>(timestamp - m_last_orientation_update) / 1'000'000.f;
    Libraries::Pad::OrbisFQuaternion orientation{};
    CalculateOrientation(m_state.angularVelocity, delta_time, m_state.orientation, orientation);
    m_state.orientation = orientation;
    m_last_orientation_update = timestamp;
}

State GameController::GuestStateLocked() const {
    State state = m_state;
    state.buttonsState &= ~m_guest_consumed_buttons;
    if (m_guest_consumed_right_trigger) {
        state.buttonsState &= ~OrbisPadButtonDataOffset::R2;
        state.axes[std::to_underlying(Axis::TriggerRight)] = 0;
    }
    state.guest_intercepted = ImGui::Core::IsGamepadInputCaptured();
    return state;
}

void GameController::PushStateLocked(u64 timestamp) {
    if (timestamp == 0) {
        timestamp = Core::GetGuestProcessTime();
    }
    m_state.UpdateAxisSmoothing(timestamp);
    if (m_state.axes[std::to_underlying(Axis::TriggerRight)] == 0 &&
        False(m_state.buttonsState & OrbisPadButtonDataOffset::R2)) {
        m_guest_consumed_right_trigger = false;
    }
    m_state.OnGyro(gyro_buf);
    m_state.OnAccel(accel_buf);
    UpdateOrientationLocked(timestamp);
    m_state.time = timestamp;
    m_state.touch_time_since_held_down =
        m_touch_down_timestamp == 0 ? 0 : timestamp - m_touch_down_timestamp;
    m_states_queue.Push(GuestStateLocked());
}

void GameController::SetLightBarRGB(u8 const r, u8 const g, u8 const b) {
    if (override_colour.has_value()) {
        if (m_sdl_gamepad) {
            SDL_SetGamepadLED(m_sdl_gamepad, override_colour->r, override_colour->g,
                              override_colour->b);
        }
        return;
    }
    colour = {r, g, b};
    if (m_sdl_gamepad != nullptr) {
        SDL_SetGamepadLED(m_sdl_gamepad, r, g, b);
    }
}

void GameController::SetLightBarRGB(Colour const c) {
    SetLightBarRGB(c.r, c.g, c.b);
}

Colour GameController::GetLightBarRGB() {
    return colour;
}

void GameController::PollLightColour() {
    if (m_sdl_gamepad != nullptr) {
        SDL_SetGamepadLED(m_sdl_gamepad, colour.r, colour.g, colour.b);
    }
}

void GameControllers::ResetLightbarColors() {
    for (auto& c : controllers) {
        auto const* u = UserManagement.GetUserByID(c->user_id);
        if (!u || !c->m_sdl_gamepad) {
            continue;
        }
        auto const i = u->user_color - 1;
        if (i < 0 || i > 3) {
            continue;
        }
        auto const& col = g_user_colours[i];
        c->override_colour = std::nullopt;
        c->SetLightBarRGB(col);
    }
}

bool GameController::SetVibration(u8 smallMotor, u8 largeMotor) {
    if (m_sdl_gamepad != nullptr) {
        // SDL takes the low frequency motor first, which is the large one.
        return SDL_RumbleGamepad(m_sdl_gamepad, (largeMotor / 255.0f) * 0xFFFF,
                                 (smallMotor / 255.0f) * 0xFFFF, -1);
    }
    return true;
}

static bool is_first_check = true;

static std::optional<Libraries::SystemNotification::BatteryStatus> MapSdlBatteryStatus(
    SDL_Gamepad* pad) {
    using BatteryStatus = Libraries::SystemNotification::BatteryStatus;
    if (!pad) {
        return BatteryStatus::NoCharge;
    }
    int percent = -1;
    const SDL_PowerState power = SDL_GetGamepadPowerInfo(pad, &percent);
    switch (power) {
    case SDL_POWERSTATE_CHARGING:
        return BatteryStatus::Charging;
    case SDL_POWERSTATE_CHARGED:
        return BatteryStatus::Level3;
    case SDL_POWERSTATE_ON_BATTERY:
        if (percent < 0) {
            return BatteryStatus::NoCharge;
        }
        if (percent <= 15) {
            return BatteryStatus::LowBlinking;
        }
        if (percent <= 40) {
            return BatteryStatus::Level1;
        }
        if (percent <= 75) {
            return BatteryStatus::Level2;
        }
        return BatteryStatus::Level3;
    case SDL_POWERSTATE_NO_BATTERY:
        return BatteryStatus::NoCharge;
    case SDL_POWERSTATE_UNKNOWN:
    case SDL_POWERSTATE_ERROR:
    default:
        return std::nullopt;
    }
}

void GameControllers::TryOpenSDLControllers() {
    using namespace Libraries::UserService;
    int controller_count;
    s32 move_count = 0;
    SDL_JoystickID* new_joysticks = SDL_GetGamepads(&controller_count);
    LOG_INFO(Input, "{} controllers are currently connected", controller_count);

    std::unordered_set<SDL_JoystickID> assigned_ids;
    std::array<bool, 4> slot_taken{false, false, false, false};

    for (int i = 0; i < 4; i++) {
        SDL_Gamepad* pad = controllers[i]->m_sdl_gamepad;
        if (pad) {
            SDL_JoystickID id = SDL_GetGamepadID(pad);
            bool still_connected = false;
            for (int j = 0; j < controller_count; j++) {
                if (new_joysticks[j] == id) {
                    still_connected = true;
                    assigned_ids.insert(id);
                    slot_taken[i] = true;
                    break;
                }
            }
            if (!still_connected) {
                const s32 disc_uid = controllers[i]->user_id;
                const std::string dev_name =
                    controllers[i]->m_pad_name.empty() ? "DUALSHOCK 4" : controllers[i]->m_pad_name;
                controllers[i]->m_pad_name.clear();
                controllers[i]->m_low_battery_notified = false;
                controllers[i]->m_pending_handover_notif = false;
                SDL_CloseGamepad(pad);
                controllers[i]->DisconnectController();
                controllers[i]->user_id = -1;
                slot_taken[i] = false;
                if (!is_first_check) {
                    Libraries::Kernel::OrbisNotificationRequest req{};
                    req.type = 3;
                    req.msg_id = 0x005;
                    req.user_id = disc_uid;
                    std::snprintf(req.message, sizeof(req.message), "%s", dev_name.c_str());
                    Libraries::Kernel::sceKernelSendNotificationRequest(0, &req, sizeof(req), 0);
                }
            }
        }
    }

    for (int j = 0; j < controller_count; j++) {
        SDL_JoystickID id = new_joysticks[j];
        if (assigned_ids.contains(id))
            continue;

        SDL_Gamepad* pad = SDL_OpenGamepad(id);
        if (!pad) {
            continue;
        }

        SDL_GUID guid = SDL_GetJoystickGUID(SDL_GetJoystickFromID(new_joysticks[j]));
        Uint16 vendor = 0, product = 0;
        SDL_GetJoystickGUIDInfo(guid, &vendor, &product, nullptr, nullptr);
        if (vendor == 0x054C &&    // Sony
            (product == 0x03D5 ||  // PSMove ZCM1
             product == 0x0C5E)) { // PSMove ZCM2
            LOG_INFO(Input, "PS Move controller found at slot {}!", j);
            if (is_first_check) { // ABSOLUTELY HORRIBLE HACK but I just want it hooked up
                // quickly
                auto c = move_controllers[move_count];
                c->m_sdl_gamepad = pad;
                auto u = UserManagement.GetDefaultUser();
                c->user_id = u.user_id;
                move_count++;
                if (SDL_SetGamepadSensorEnabled(c->m_sdl_gamepad, SDL_SENSOR_GYRO, true)) {
                    const float poll_rate =
                        SDL_GetGamepadSensorDataRate(c->m_sdl_gamepad, SDL_SENSOR_GYRO);
                    LOG_INFO(Input, "Gyro initialized, poll rate: {}", poll_rate);
                } else {
                    LOG_ERROR(Input, "Failed to initialize gyro controls for gamepad {}",
                              c->user_id);
                }
                if (SDL_SetGamepadSensorEnabled(c->m_sdl_gamepad, SDL_SENSOR_ACCEL, true)) {
                    const float poll_rate =
                        SDL_GetGamepadSensorDataRate(c->m_sdl_gamepad, SDL_SENSOR_ACCEL);
                    LOG_INFO(Input, "Accel initialized, poll rate: {}", poll_rate);
                } else {
                    LOG_ERROR(Input, "Failed to initialize accel controls for gamepad {}",
                              c->user_id);
                }
            }
            continue;
        }

        for (int i = 0; i < 4; i++) {
            if (!slot_taken[i]) {
                auto u = UserManagement.GetUserByPlayerIndex(i + 1);
                if (!u) {
                    LOG_INFO(Input, "User {} not found", i + 1);
                    continue; // for now, if you don't specify who Player N is in the config,
                              // Player N won't be registered at all
                }
                auto* c = controllers[i];
                LOG_INFO(Input, "Gamepad registered for slot {}! Handle: {}", i,
                         SDL_GetGamepadID(pad));
                slot_taken[i] = true;
                c->user_id = u->user_id;
                UserManagement.LoginUser(u, i + 1);
                c->ConnectController(pad);
                const char* raw_name = SDL_GetGamepadName(pad);
                c->m_pad_name = raw_name ? raw_name : "DUALSHOCK 4";
                if (const auto bat = MapSdlBatteryStatus(pad)) {
                    c->m_pending_handover_notif = false;
                    c->m_low_battery_notified =
                        (*bat == Libraries::SystemNotification::BatteryStatus::LowBlinking);
                    Libraries::SystemNotification::AddDeviceHandoverNotification(
                        u->user_id, u->user_name, *bat);
                } else {
                    c->m_pending_handover_notif = true;
                    c->m_connect_time = std::chrono::steady_clock::now();
                }
                if (EmulatorSettings.IsMotionControlsEnabled()) {
                    if (SDL_SetGamepadSensorEnabled(c->m_sdl_gamepad, SDL_SENSOR_GYRO, true)) {
                        const float poll_rate =
                            SDL_GetGamepadSensorDataRate(c->m_sdl_gamepad, SDL_SENSOR_GYRO);
                        LOG_INFO(Input, "Gyro initialized, poll rate: {}", poll_rate);
                    } else {
                        LOG_ERROR(Input, "Failed to initialize gyro controls for gamepad {}",
                                  c->user_id);
                    }
                    if (SDL_SetGamepadSensorEnabled(c->m_sdl_gamepad, SDL_SENSOR_ACCEL, true)) {
                        const float poll_rate =
                            SDL_GetGamepadSensorDataRate(c->m_sdl_gamepad, SDL_SENSOR_ACCEL);
                        LOG_INFO(Input, "Accel initialized, poll rate: {}", poll_rate);
                    } else {
                        LOG_ERROR(Input, "Failed to initialize accel controls for gamepad {}",
                                  c->user_id);
                    }
                }
                break;
            }
        }
    }
    if (is_first_check) [[unlikely]] {
        is_first_check = false;
        if (controller_count - move_count == 0) {
            auto u = UserManagement.GetUserByPlayerIndex(1);
            controllers[0]->user_id = u->user_id;
            controllers[0]->ConnectController(nullptr);
            UserManagement.LoginUser(u, 1);
        }
    }
    SDL_free(new_joysticks);
}

void GameControllers::OnGamepadBatteryEvent(SDL_JoystickID id) {
    SDL_Gamepad* pad = SDL_GetGamepadFromID(id);
    if (!pad) {
        return;
    }
    for (int i = 0; i < 4; ++i) {
        auto* c = controllers[i];
        if (c->m_sdl_gamepad != pad) {
            continue;
        }
        const auto bat = MapSdlBatteryStatus(pad);
        if (!bat.has_value()) {
            break;
        }
        if (c->m_pending_handover_notif) {
            c->m_pending_handover_notif = false;
            c->m_low_battery_notified =
                (*bat == Libraries::SystemNotification::BatteryStatus::LowBlinking);
            auto* u = UserManagement.GetUserByID(c->user_id);
            Libraries::SystemNotification::AddDeviceHandoverNotification(
                c->user_id, u ? u->user_name : "", *bat);
            break;
        }
        Libraries::SystemNotification::UpdateDeviceBatteryStatus(c->user_id, *bat);
        if (*bat == Libraries::SystemNotification::BatteryStatus::LowBlinking) {
            if (!c->m_low_battery_notified) {
                c->m_low_battery_notified = true;
                Libraries::Kernel::OrbisNotificationRequest req{};
                req.type = 3;
                req.msg_id = 0x004;
                req.user_id = c->user_id;
                const std::string dev_name = c->m_pad_name.empty() ? "DUALSHOCK 4" : c->m_pad_name;
                std::snprintf(req.message, sizeof(req.message), "%s", dev_name.c_str());
                Libraries::Kernel::sceKernelSendNotificationRequest(0, &req, sizeof(req), 0);
            }
        } else if (*bat == Libraries::SystemNotification::BatteryStatus::Charging ||
                   *bat == Libraries::SystemNotification::BatteryStatus::Level2 ||
                   *bat == Libraries::SystemNotification::BatteryStatus::Level3) {
            c->m_low_battery_notified = false;
        }
        break;
    }
}

void GameControllers::FlushPendingNotifications() {
    const auto now = std::chrono::steady_clock::now();
    for (int i = 0; i < 4; ++i) {
        auto* c = controllers[i];
        if (!c->m_pending_handover_notif || !c->m_sdl_gamepad) {
            continue;
        }
        if (const auto bat = MapSdlBatteryStatus(c->m_sdl_gamepad)) {
            c->m_pending_handover_notif = false;
            c->m_low_battery_notified =
                (*bat == Libraries::SystemNotification::BatteryStatus::LowBlinking);
            auto* u = UserManagement.GetUserByID(c->user_id);
            Libraries::SystemNotification::AddDeviceHandoverNotification(
                c->user_id, u ? u->user_name : "", *bat);
        } else if (now - c->m_connect_time >= std::chrono::milliseconds(300)) {
            c->m_pending_handover_notif = false;
            auto* u = UserManagement.GetUserByID(c->user_id);
            Libraries::SystemNotification::AddDeviceHandoverNotification(
                c->user_id, u ? u->user_name : "",
                Libraries::SystemNotification::BatteryStatus::NoCharge);
        }
    }
}
u8 GameControllers::GetGamepadIndexFromJoystickId(SDL_JoystickID id) {
    auto g = SDL_GetGamepadFromID(id);
    ASSERT(g != nullptr);
    for (int i = 0; i < 5; i++) {
        if (controllers[i]->m_sdl_gamepad == g) {
            return i;
        }
    }
    return -1;
}

u8 GameControllers::GetMoveIndexFromJoystickId(SDL_JoystickID id) {
    auto g = SDL_GetGamepadFromID(id);
    for (int i = 0; i < 4; i++) {
        if (move_controllers[i]->m_sdl_gamepad == g) {
            return i;
        }
    }
    return -1;
}

std::optional<u8> GameControllers::GetControllerIndexFromUserID(s32 user_id) {
    auto const u = UserManagement.GetUserByID(user_id);
    if (!u) {
        return std::nullopt;
    }
    return u->player_index - 1;
}

std::optional<u8> GameControllers::GetControllerIndexFromControllerID(s32 controller_id) {
    if (controller_id < 1 || controller_id > 5) {
        return std::nullopt;
    }
    return controller_id - 1;
}

} // namespace Input
