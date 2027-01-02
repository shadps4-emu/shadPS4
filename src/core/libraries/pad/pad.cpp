// SPDX-FileCopyrightText: Copyright 2024-2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "common/elf_info.h"
#include "common/logging/log.h"
#include "common/singleton.h"
#include "core/emulator_settings.h"
#include "core/kernel/process.h"
#include "core/libraries/kernel/process.h"
#include "core/libraries/libs.h"
#include "core/libraries/pad/pad_errors.h"
#include "core/libraries/system/systemservice.h"
#include "core/user_settings.h"
#include "imgui/renderer/imgui_core.h"
#include "input/controller.h"
#include "pad.h"

#include <algorithm>
#include <array>
#include <mutex>
#include <optional>
#include <unordered_set>

namespace Libraries::Pad {

using Input::GameController;
using Input::GameControllers;
using namespace Libraries::UserService;

struct HandleKey {
    OrbisUserServiceUserId id;
    s32 device_class;
    s32 index;
    s32 pid;

    bool operator==(const HandleKey&) const = default;
};
struct HandleKeyHash {
    std::size_t operator()(const HandleKey& k) const {
        std::size_t h1 = std::hash<OrbisUserServiceUserId>{}(k.id);
        std::size_t h2 = std::hash<s32>{}(k.device_class);
        std::size_t h3 = std::hash<s32>{}(k.index);
        std::size_t h4 = std::hash<s32>{}(k.pid);
        return h1 ^ (h2 << 1) ^ (h3 << 2) ^ (h4 << 3);
    }
};

struct PadHandleEntry {
    s32 pid;
    GameController* controller;
};

static std::mutex g_pad_mutex;
static u64 pad_handle_counter = 1;
static std::unordered_set<s32> g_initialized_pids{};
static std::unordered_set<s32> g_privileged_pids{};
static std::atomic<bool> g_force_intercepted{false};
static std::unordered_map<HandleKey, s32, HandleKeyHash> pad_handle_map{};
static std::unordered_map<s32, PadHandleEntry> handle_to_controller_map{};

static s32 CurrentPadPid() {
    const auto* proc = Core::TryCurProc();
    return proc ? proc->pid : 0;
}

static GameController* FindControllerByHandle(s32 handle) {
    std::scoped_lock lock{g_pad_mutex};
    const auto it = handle_to_controller_map.find(handle);
    return it != handle_to_controller_map.end() ? it->second.controller : nullptr;
}

int PS4_SYSV_ABI scePadClose(s32 handle) {
    LOG_WARNING(Lib_Pad, "called, handle: {}", handle);
    std::scoped_lock lock{g_pad_mutex};
    if (handle_to_controller_map.erase(handle) == 0) {
        return ORBIS_PAD_ERROR_INVALID_HANDLE;
    }
    for (auto it = pad_handle_map.begin(); it != pad_handle_map.end(); ++it) {
        if (it->second == handle) {
            pad_handle_map.erase(it);
            break;
        }
    }
    return ORBIS_OK;
}

int PS4_SYSV_ABI scePadConnectPort() {
    LOG_ERROR(Lib_Pad, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI scePadDeviceClassGetExtendedInformation(
    s32 handle, OrbisPadDeviceClassExtendedInformation* pExtInfo) {
    if (FindControllerByHandle(handle) == nullptr) {
        return ORBIS_PAD_ERROR_INVALID_HANDLE;
    }
    LOG_ERROR(Lib_Pad, "(STUBBED) called");
    std::memset(pExtInfo, 0, sizeof(OrbisPadDeviceClassExtendedInformation));
    if (EmulatorSettings.IsUsingSpecialPad()) {
        pExtInfo->deviceClass = (OrbisPadDeviceClass)EmulatorSettings.GetSpecialPadClass();
    }
    return ORBIS_OK;
}

int PS4_SYSV_ABI scePadDeviceClassParseData(s32 handle, const OrbisPadData* pData,
                                            OrbisPadDeviceClassData* pDeviceClassData) {
    LOG_ERROR(Lib_Pad, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI scePadDeviceOpen(u64 deviceId, s32 type, s32 index) {
    LOG_DEBUG(Lib_Pad, "deviceId={:#x}, type={}, index={}", deviceId, type, index);
    const s32 pid = CurrentPadPid();
    if (deviceId < ORBIS_PAD_DEVICE_ID_BASE || deviceId >= ORBIS_PAD_DEVICE_ID_BASE + 4) {
        return ORBIS_PAD_ERROR_INVALID_ARG;
    }
    const size_t slot = static_cast<size_t>(deviceId - ORBIS_PAD_DEVICE_ID_BASE);
    auto& controllers = *Common::Singleton<GameControllers>::Instance();
    auto* controller = controllers[slot];
    std::scoped_lock lock{g_pad_mutex};
    if (!g_initialized_pids.contains(pid)) {
        return ORBIS_PAD_ERROR_NOT_INITIALIZED;
    }
    for (const auto& [existing_handle, existing_entry] : handle_to_controller_map) {
        if (existing_entry.pid == pid && existing_entry.controller == controller) {
            return existing_handle;
        }
    }
    const s32 new_handle = static_cast<s32>(pad_handle_counter++);
    handle_to_controller_map[new_handle] = {pid, controller};
    if (controller->user_id != Libraries::UserService::ORBIS_USER_SERVICE_USER_ID_INVALID) {
        pad_handle_map[{controller->user_id, type, index, pid}] = new_handle;
    }
    return new_handle;
}

int PS4_SYSV_ABI scePadDisableVibration() {
    LOG_ERROR(Lib_Pad, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI scePadDisconnectDevice() {
    LOG_ERROR(Lib_Pad, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI scePadDisconnectPort() {
    LOG_ERROR(Lib_Pad, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI scePadEnableAutoDetect() {
    LOG_ERROR(Lib_Pad, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI scePadEnableExtensionPort() {
    LOG_ERROR(Lib_Pad, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI scePadEnableSpecificDeviceClass() {
    LOG_ERROR(Lib_Pad, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI scePadEnableUsbConnection() {
    LOG_ERROR(Lib_Pad, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI scePadGetBluetoothAddress() {
    LOG_ERROR(Lib_Pad, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI scePadGetCapability(u32 handle, u32* pCapability) {
    LOG_DEBUG(Lib_Pad, "handle={:#x}", handle);
    const s32 pid = CurrentPadPid();
    {
        std::scoped_lock lock{g_pad_mutex};
        if (!g_initialized_pids.contains(pid)) {
            return ORBIS_PAD_ERROR_NOT_INITIALIZED;
        }
    }
    if (pCapability == nullptr) {
        return ORBIS_PAD_ERROR_INVALID_ARG;
    }
    *pCapability = 0;
    return ORBIS_OK;
}

int PS4_SYSV_ABI scePadGetControllerInformation(s32 handle, OrbisPadControllerInformation* pInfo) {
    LOG_DEBUG(Lib_Pad, "called handle = {}", handle);
    auto* controller = FindControllerByHandle(handle);
    if (controller == nullptr) {
        return ORBIS_PAD_ERROR_INVALID_HANDLE;
    }
    const Input::State state = controller->ReadState();

    std::memset(pInfo, 0, sizeof(OrbisPadControllerInformation));
    pInfo->touchPadInfo.pixelDensity = 1;
    pInfo->touchPadInfo.resolution.x = 1920;
    pInfo->touchPadInfo.resolution.y = 942; // DualShock 4; touch y is sent as 0..941
    pInfo->stickInfo.deadZoneLeft = 1;
    pInfo->stickInfo.deadZoneRight = 1;
    pInfo->connectionType = ORBIS_PAD_CONNECTION_TYPE_LOCAL;
    pInfo->connectedCount = state.connected_count;
    pInfo->deviceClass = OrbisPadDeviceClass::Standard;
    pInfo->connected = state.connected;
    if (state.connected) {
        pInfo->deviceClass = EmulatorSettings.IsUsingSpecialPad()
                                 ? (OrbisPadDeviceClass)EmulatorSettings.GetSpecialPadClass()
                                 : OrbisPadDeviceClass::Standard;
    }
    LOG_DEBUG(Lib_Pad, "c: {} cc: {}, ct: {}, dc: {}", pInfo->connected, pInfo->connectedCount,
              pInfo->connectionType, std::to_underlying(pInfo->deviceClass));
    return ORBIS_OK;
}

int PS4_SYSV_ABI scePadGetDataInternal() {
    LOG_ERROR(Lib_Pad, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI scePadGetDeviceId() {
    LOG_ERROR(Lib_Pad, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI scePadGetDeviceInfo() {
    LOG_ERROR(Lib_Pad, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI scePadGetExtControllerInformation(s32 handle,
                                                   OrbisPadExtendedControllerInformation* pInfo) {
    LOG_INFO(Lib_Pad, "called handle = {}", handle);
    std::memset(pInfo, 0, sizeof(OrbisPadExtendedControllerInformation));
    return scePadGetControllerInformation(handle, &pInfo->base);
}

int PS4_SYSV_ABI scePadGetExtensionUnitInfo() {
    LOG_ERROR(Lib_Pad, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI scePadGetFeatureReport() {
    LOG_ERROR(Lib_Pad, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI scePadGetHandle(Libraries::UserService::OrbisUserServiceUserId userId, s32 type,
                                 s32 index) {
    const s32 pid = CurrentPadPid();
    s32 pad_handle = ORBIS_PAD_ERROR_NO_HANDLE;
    {
        std::scoped_lock lock{g_pad_mutex};
        if (!g_initialized_pids.contains(pid)) {
            return ORBIS_PAD_ERROR_NOT_INITIALIZED;
        }
        if (userId == -1) {
            return ORBIS_PAD_ERROR_NO_HANDLE;
        }
        auto it = pad_handle_map.find({userId, type, index, pid});
        if (it == pad_handle_map.end()) {
            return ORBIS_PAD_ERROR_NO_HANDLE;
        }
        pad_handle = it->second;
    }
    LOG_DEBUG(Lib_Pad, "called, userid: {}, out pad handle: {}", userId, pad_handle);
    return pad_handle;
}

int PS4_SYSV_ABI scePadGetIdleCount() {
    LOG_ERROR(Lib_Pad, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI scePadGetInfo(OrbisPadInfo* data) {
    LOG_WARNING(Lib_Pad, "(DUMMY) called");
    if (!data) {
        return ORBIS_PAD_ERROR_INVALID_ARG;
    }
    auto& controllers = *Common::Singleton<GameControllers>::Instance();
    auto col = controllers[0]->GetLightBarRGB();
    std::memset(data, 0, sizeof(OrbisPadInfo));
    data->unk1 = 0x1;
    data->pad_handle = 1;
    data->unk3 = 0x00000101;
    data->colour = col.r + (col.g << 8) + (col.b << 16);
    return ORBIS_OK;
}

int PS4_SYSV_ABI scePadGetInfoByPortType() {
    LOG_ERROR(Lib_Pad, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI scePadGetLicenseControllerInformation() {
    LOG_ERROR(Lib_Pad, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI scePadGetMotionSensorPosition() {
    LOG_ERROR(Lib_Pad, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI scePadGetMotionTimerUnit() {
    LOG_ERROR(Lib_Pad, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI scePadGetSphereRadius() {
    LOG_ERROR(Lib_Pad, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI scePadGetVersionInfo() {
    LOG_ERROR(Lib_Pad, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI scePadInit() {
    LOG_DEBUG(Lib_Pad, "called pid={}", CurrentPadPid());
    std::scoped_lock lock{g_pad_mutex};
    g_initialized_pids.insert(CurrentPadPid());
    return ORBIS_OK;
}

int PS4_SYSV_ABI scePadIsBlasterConnected() {
    LOG_ERROR(Lib_Pad, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI scePadIsDS4Connected() {
    LOG_ERROR(Lib_Pad, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI scePadIsLightBarBaseBrightnessControllable() {
    LOG_ERROR(Lib_Pad, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI scePadIsMoveConnected() {
    LOG_ERROR(Lib_Pad, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI scePadIsMoveReproductionModel() {
    LOG_ERROR(Lib_Pad, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI scePadIsValidHandle() {
    LOG_ERROR(Lib_Pad, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI scePadMbusInit() {
    {
        std::scoped_lock lock{g_pad_mutex};
        g_initialized_pids.insert(CurrentPadPid());
    }
    Common::Singleton<GameControllers>::Instance()->TryOpenSDLControllers();
    return ORBIS_OK;
}

int PS4_SYSV_ABI scePadMbusTerm() {
    LOG_ERROR(Lib_Pad, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI scePadOpen(Libraries::UserService::OrbisUserServiceUserId userId, s32 type,
                            s32 index, const OrbisPadOpenParam* pParam) {
    const s32 pid = CurrentPadPid();
    if (userId < 0) {
        LOG_ERROR(Lib_Pad, "Invalid userId={} for pid={}", userId, pid);
        return ORBIS_DEVICE_SERVICE_ERROR_INVALID_USER;
    }
    auto& controllers = *Common::Singleton<GameControllers>::Instance();
    s32 new_handle = 0;
    s32 controller_slot = -1;
    if (userId == ORBIS_USER_SERVICE_USER_ID_SYSTEM) {
        if (type != ORBIS_PAD_PORT_TYPE_REMOTE_CONTROL) {
            LOG_ERROR(Lib_Pad, "Invalid port type={} for system user pid={}", type, pid);
            return ORBIS_DEVICE_SERVICE_ERROR_INVALID_USER;
        }
        std::scoped_lock lock{g_pad_mutex};
        if (!g_initialized_pids.contains(pid)) {
            return ORBIS_PAD_ERROR_NOT_INITIALIZED;
        }
        if (pad_handle_map.find({userId, type, index, pid}) != pad_handle_map.end()) {
            return ORBIS_PAD_ERROR_ALREADY_OPENED;
        }
        new_handle = static_cast<s32>(pad_handle_counter++);
        pad_handle_map[{userId, type, index, pid}] = new_handle;
        handle_to_controller_map[new_handle] = {pid, controllers[4]};
        LOG_INFO(Lib_Pad, "Opened a TV remote device, out handle: {}", new_handle);
        return new_handle;
    }
    if (type == ORBIS_PAD_PORT_TYPE_REMOTE_CONTROL) {
        return ORBIS_PAD_ERROR_INVALID_ARG;
    }
    auto u = UserManagement.GetUserByID(userId);
    if (u) {
        controller_slot = u->player_index - 1;
    } else {
        for (s32 i = 0; i < 4; ++i) {
            if (controllers[i] != nullptr && controllers[i]->user_id == userId) {
                controller_slot = i;
                break;
            }
        }
    }
    if (controller_slot < 0) {
        LOG_ERROR(Lib_Pad, "User not logged in: userId={:#x}, pid={}", userId, pid);
        return ORBIS_DEVICE_SERVICE_ERROR_USER_NOT_LOGIN;
    }
    {
        std::scoped_lock lock{g_pad_mutex};
        if (!g_initialized_pids.contains(pid)) {
            LOG_ERROR(Lib_Pad, "Pad not initialized for pid={}", pid);
            return ORBIS_PAD_ERROR_NOT_INITIALIZED;
        }
        if (pad_handle_map.find({userId, type, index, pid}) != pad_handle_map.end()) {
            LOG_ERROR(Lib_Pad, "Already opened userId={:#x}, type={}, index={}, pid={}", userId,
                      type, index, pid);
            return ORBIS_PAD_ERROR_ALREADY_OPENED;
        }
        new_handle = static_cast<s32>(pad_handle_counter++);
        pad_handle_map[{userId, type, index, pid}] = new_handle;
        handle_to_controller_map[new_handle] = {
            pid,
            controllers[type == (EmulatorSettings.IsUsingSpecialPad() ? 2 : 0) ? controller_slot
                                                                               : 4]};
    }
    LOG_INFO(
        Lib_Pad,
        "called pid = {}, user_id = {}, type = {}, index = {}, player index = {}, out handle = {}",
        pid, userId, type, index, controller_slot + 1, new_handle);
    scePadResetLightBar(new_handle);
    scePadResetOrientation(new_handle);
    return new_handle;
}

int PS4_SYSV_ABI scePadOpenExt(Libraries::UserService::OrbisUserServiceUserId userId, s32 type,
                               s32 index, const OrbisPadOpenExtParam* pParam) {
    LOG_WARNING(Lib_Pad, "Redirect to scePadOpen");
    return scePadOpen(userId, type, index, nullptr);
}

int PS4_SYSV_ABI scePadOpenExt2() {
    LOG_ERROR(Lib_Pad, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI scePadOutputReport() {
    LOG_ERROR(Lib_Pad, "(STUBBED) called");
    return ORBIS_OK;
}

int ProcessStates(OrbisPadData* pData, const Input::State* states, s32 num,
                  bool gamepad_input_intercepted) {
    if (num > 0 && !states[0].connected) {
        pData[0] = {};
        pData[0].orientation = {0.0f, 0.0f, 0.0f, 1.0f};
        pData[0].connected = false;
        return 1;
    }

    const auto* proc = Core::TryCurProc();
    const s32 controller_focus = Libraries::Kernel::GetControllerFocusAppId();
    bool proc_privileged = false;
    if (proc != nullptr) {
        std::scoped_lock lock{g_pad_mutex};
        proc_privileged = g_privileged_pids.contains(proc->pid);
    }
    const bool impose_overlaid = Libraries::SystemService::IsImposeScreenOverlaid();
    const s32 application_focus = Libraries::Kernel::GetApplicationFocusAppId();
    const bool shell_owns_focus =
        proc_privileged && (impose_overlaid || (controller_focus == -1 && proc != nullptr &&
                                                proc->app_id == application_focus));
    const bool unfocused_controller = controller_focus != 0 && proc != nullptr &&
                                      proc->app_id != controller_focus && !shell_owns_focus;
    const bool input_intercepted =
        gamepad_input_intercepted || ImGui::Core::IsGamepadInputCaptured() ||
        (!proc_privileged &&
         (g_force_intercepted.load(std::memory_order_relaxed) || impose_overlaid)) ||
        unfocused_controller;
    for (int i = 0; i < num; i++) {
        pData[i] = {};
        if (input_intercepted || states[i].guest_intercepted) {
            pData[i].buttons = OrbisPadButtonDataOffset::Intercepted;
            if (proc_privileged && !ImGui::Core::IsGamepadInputCaptured()) {
                pData[i].buttons |= (states[i].buttonsState & (OrbisPadButtonDataOffset::PS |
                                                               OrbisPadButtonDataOffset::Share));
            }
            pData[i].leftStick = {128, 128};
            pData[i].rightStick = {128, 128};
            pData[i].orientation = {0.0f, 0.0f, 0.0f, 1.0f};
            pData[i].connected = states[i].connected;
            pData[i].timestamp = states[i].time;
            pData[i].connectedCount = states[i].connected_count;
            pData[i].deviceUniqueDataLen = 0;
            continue;
        }

        pData[i].buttons = states[i].buttonsState;
        if (!proc_privileged) {
            pData[i].buttons &= ~(OrbisPadButtonDataOffset::PS | OrbisPadButtonDataOffset::Share);
        }
        pData[i].leftStick.x = states[i].axes[static_cast<int>(Input::Axis::LeftX)];
        pData[i].leftStick.y = states[i].axes[static_cast<int>(Input::Axis::LeftY)];
        pData[i].rightStick.x = states[i].axes[static_cast<int>(Input::Axis::RightX)];
        pData[i].rightStick.y = states[i].axes[static_cast<int>(Input::Axis::RightY)];
        pData[i].analogButtons.l2 = states[i].axes[static_cast<int>(Input::Axis::TriggerLeft)];
        pData[i].analogButtons.r2 = states[i].axes[static_cast<int>(Input::Axis::TriggerRight)];
        pData[i].acceleration.x = states[i].acceleration.x * 0.098;
        pData[i].acceleration.y = states[i].acceleration.y * 0.098;
        pData[i].acceleration.z = states[i].acceleration.z * 0.098;
        pData[i].angularVelocity.x = states[i].angularVelocity.x;
        pData[i].angularVelocity.y = states[i].angularVelocity.y;
        pData[i].angularVelocity.z = states[i].angularVelocity.z;
        pData[i].orientation = states[i].orientation;
        pData[i].touchData.touchNum =
            (states[i].touchpad[0].state ? 1 : 0) + (states[i].touchpad[1].state ? 1 : 0);

        if (!states[i].touchpad[0].state && states[i].touchpad[1].state) {
            pData[i].touchData.touch[0].x = states[i].touchpad[1].x;
            pData[i].touchData.touch[0].y = states[i].touchpad[1].y;
            pData[i].touchData.touch[0].id = states[i].touchpad[1].ID;
        } else {
            pData[i].touchData.touch[0].x = states[i].touchpad[0].x;
            pData[i].touchData.touch[0].y = states[i].touchpad[0].y;
            pData[i].touchData.touch[0].id = states[i].touchpad[0].ID;
            pData[i].touchData.touch[1].x = states[i].touchpad[1].x;
            pData[i].touchData.touch[1].y = states[i].touchpad[1].y;
            pData[i].touchData.touch[1].id = states[i].touchpad[1].ID;
        }
        if (Common::ElfInfo::Instance().FirmwareVer() > Common::ElfInfo::FW_350) {
            pData[i].touchData.time_since_touch_held_down = states[i].touch_time_since_held_down;
        }
        pData[i].connected = states[i].connected;
        pData[i].timestamp = states[i].time;
        pData[i].connectedCount = states[i].connected_count;
        pData[i].deviceUniqueDataLen = 0;
    }

    return num;
}

int PS4_SYSV_ABI scePadRead(s32 handle, OrbisPadData* pData, s32 num) {
    LOG_TRACE(Lib_Pad, "called");
    if (pData == nullptr || num < 1 || num > ORBIS_PAD_MAX_DATA_NUM) {
        return ORBIS_PAD_ERROR_INVALID_ARG;
    }
    auto* controller = FindControllerByHandle(handle);
    if (controller == nullptr) {
        return ORBIS_PAD_ERROR_INVALID_HANDLE;
    }
    std::array<Input::State, ORBIS_PAD_MAX_DATA_NUM> states;
    const bool gamepad_input_intercepted = ImGui::Core::IsGamepadInputCaptured();
    const int ret_num = controller->ReadStates(states.data(), num);
    return ProcessStates(pData, states.data(), ret_num,
                         gamepad_input_intercepted || ImGui::Core::IsGamepadInputCaptured());
}

int PS4_SYSV_ABI scePadReadBlasterForTracker() {
    LOG_ERROR(Lib_Pad, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI scePadReadExt(s32 handle, OrbisPadData* pData, s32 num) {
    LOG_TRACE(Lib_Pad, "handle: {}, num: {}", handle, num);
    // We don't currently support extensions, pass through.
    return scePadRead(handle, pData, num);
}

int PS4_SYSV_ABI scePadReadForTracker() {
    LOG_ERROR(Lib_Pad, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI scePadReadHistory() {
    LOG_ERROR(Lib_Pad, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI scePadReadState(s32 handle, OrbisPadData* pData) {
    LOG_TRACE(Lib_Pad, "handle: {}", handle);
    const int result = scePadRead(handle, pData, 1);
    return result < 0 ? result : ORBIS_OK;
}

int PS4_SYSV_ABI scePadReadStateExt(s32 handle, OrbisPadData* pData) {
    LOG_TRACE(Lib_Pad, "handle: {}", handle);
    // We don't currently support extensions, pass through.
    return scePadReadState(handle, pData);
}

int PS4_SYSV_ABI scePadResetLightBar(s32 handle) {
    LOG_DEBUG(Lib_Pad, "called, handle: {}", handle);
    auto* controller_ptr = FindControllerByHandle(handle);
    if (controller_ptr == nullptr) {
        return ORBIS_PAD_ERROR_INVALID_HANDLE;
    }
    auto& controller = *controller_ptr;
    auto u = UserManagement.GetUserByPlayerIndex(controller.user_id);
    s32 colour_index = u ? u->user_color - 1 : 0;
    Input::Colour colour{255, 0, 0};
    if (colour_index >= 0 && colour_index <= 3) {
        colour = Input::g_user_colours[colour_index];
    } else {
        LOG_ERROR(Lib_Pad, "Invalid user colour value {} for controller {}, falling back to blue",
                  colour_index, handle);
    }
    controller.SetLightBarRGB(colour);
    return ORBIS_OK;
}

int PS4_SYSV_ABI scePadResetLightBarAll() {
    LOG_ERROR(Lib_Pad, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI scePadResetLightBarAllByPortType() {
    LOG_ERROR(Lib_Pad, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI scePadResetOrientation(s32 handle) {
    LOG_INFO(Lib_Pad, "scePadResetOrientation called handle = {}", handle);

    auto* controller = FindControllerByHandle(handle);
    if (controller == nullptr) {
        return ORBIS_PAD_ERROR_INVALID_HANDLE;
    }
    controller->ResetOrientation();

    return ORBIS_OK;
}

int PS4_SYSV_ABI scePadResetOrientationForTracker() {
    LOG_ERROR(Lib_Pad, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI scePadSetAngularVelocityBiasCorrectionState() {
    LOG_ERROR(Lib_Pad, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI scePadSetAngularVelocityDeadbandState(s32 handle, bool bEnable) {
    LOG_ERROR(Lib_Pad, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI scePadSetAutoPowerOffCount() {
    LOG_ERROR(Lib_Pad, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI scePadSetButtonRemappingInfo() {
    LOG_ERROR(Lib_Pad, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI scePadSetConnection() {
    LOG_ERROR(Lib_Pad, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI scePadSetExtensionReport() {
    LOG_ERROR(Lib_Pad, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI scePadSetFeatureReport() {
    LOG_ERROR(Lib_Pad, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI scePadSetForceIntercepted(bool intercepted) {
    const s32 pid = CurrentPadPid();
    {
        std::scoped_lock lock{g_pad_mutex};
        if (!g_initialized_pids.contains(pid)) {
            return ORBIS_PAD_ERROR_NOT_INITIALIZED;
        }
    }
    g_force_intercepted.store(intercepted, std::memory_order_relaxed);
    LOG_INFO(Lib_Pad, "called pid={}, intercepted={}", pid, intercepted);
    return ORBIS_OK;
}

int PS4_SYSV_ABI scePadSetLightBar(s32 handle, const OrbisPadLightBarParam* pParam) {
    auto* controller = FindControllerByHandle(handle);
    if (controller == nullptr) {
        return ORBIS_PAD_ERROR_INVALID_HANDLE;
    }
    if (pParam != nullptr) {
        LOG_DEBUG(Lib_Pad, "called handle = {} rgb = {} {} {}", handle, pParam->r, pParam->g,
                  pParam->b);

        if (pParam->r < 0xD && pParam->g < 0xD && pParam->b < 0xD) {
            LOG_TRACE(Lib_Pad, "Invalid lightbar setting");
            return ORBIS_PAD_ERROR_INVALID_LIGHTBAR_SETTING;
        }

        controller->SetLightBarRGB(pParam->r, pParam->g, pParam->b);
        return ORBIS_OK;
    }
    return ORBIS_PAD_ERROR_INVALID_ARG;
}

int PS4_SYSV_ABI scePadSetLightBarBaseBrightness() {
    LOG_ERROR(Lib_Pad, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI scePadSetLightBarBlinking() {
    LOG_ERROR(Lib_Pad, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI scePadSetLightBarForTracker(s32 handle, const OrbisPadLightBarParam* pParam) {
    LOG_INFO(Lib_Pad, "called, r: {} g: {} b: {}", pParam->r, pParam->g, pParam->b);
    auto* controller = FindControllerByHandle(handle);
    if (controller == nullptr) {
        return ORBIS_PAD_ERROR_INVALID_HANDLE;
    }
    controller->SetLightBarRGB(pParam->r, pParam->g, pParam->b);
    return ORBIS_OK;
}

int PS4_SYSV_ABI scePadSetLoginUserNumber() {
    LOG_ERROR(Lib_Pad, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI scePadSetMotionSensorState(s32 handle, bool bEnable) {
    LOG_ERROR(Lib_Pad, "(STUBBED) called");
    return ORBIS_OK;
    // it's already handled by the SDL backend and will be on no matter what
    // (assuming the controller supports it)
}

int PS4_SYSV_ABI scePadSetProcessFocus() {
    LOG_ERROR(Lib_Pad, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI scePadSetProcessPrivilege(bool privilege) {
    const s32 pid = CurrentPadPid();
    std::scoped_lock lock{g_pad_mutex};
    if (!g_initialized_pids.contains(pid)) {
        return ORBIS_PAD_ERROR_NOT_INITIALIZED;
    }
    if (privilege) {
        g_privileged_pids.insert(pid);
    } else {
        g_privileged_pids.erase(pid);
    }
    LOG_INFO(Lib_Pad, "called pid={}, privilege={}", pid, privilege);
    return ORBIS_OK;
}

int PS4_SYSV_ABI scePadSetProcessPrivilegeOfButtonRemapping() {
    LOG_ERROR(Lib_Pad, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI scePadSetShareButtonMaskForRemotePlay() {
    LOG_ERROR(Lib_Pad, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI scePadSetTiltCorrectionState(s32 handle, bool bEnable) {
    LOG_ERROR(Lib_Pad, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI scePadSetUserColor() {
    LOG_ERROR(Lib_Pad, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI scePadSetVibration(s32 handle, const OrbisPadVibrationParam* pParam) {
    auto* controller = FindControllerByHandle(handle);
    if (controller == nullptr) {
        return ORBIS_PAD_ERROR_INVALID_HANDLE;
    }
    if (pParam != nullptr) {
        LOG_DEBUG(Lib_Pad, "scePadSetVibration called handle = {} data = {} , {}", handle,
                  pParam->smallMotor, pParam->largeMotor);
        controller->SetVibration(pParam->smallMotor, pParam->largeMotor);
        return ORBIS_OK;
    }
    return ORBIS_PAD_ERROR_INVALID_ARG;
}

int PS4_SYSV_ABI scePadSetVibrationForce() {
    LOG_ERROR(Lib_Pad, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI scePadSetVrTrackingMode() {
    LOG_ERROR(Lib_Pad, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI scePadShareOutputData() {
    LOG_ERROR(Lib_Pad, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI scePadStartRecording() {
    LOG_ERROR(Lib_Pad, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI scePadStopRecording() {
    LOG_ERROR(Lib_Pad, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI scePadSwitchConnection() {
    LOG_ERROR(Lib_Pad, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI scePadVertualDeviceAddDevice() {
    LOG_ERROR(Lib_Pad, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI scePadVirtualDeviceAddDevice() {
    LOG_ERROR(Lib_Pad, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI scePadVirtualDeviceDeleteDevice() {
    LOG_ERROR(Lib_Pad, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI scePadVirtualDeviceDisableButtonRemapping() {
    LOG_ERROR(Lib_Pad, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI scePadVirtualDeviceGetRemoteSetting() {
    LOG_ERROR(Lib_Pad, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI scePadVirtualDeviceInsertData() {
    LOG_ERROR(Lib_Pad, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI Func_298D21481F94C9FA() {
    LOG_ERROR(Lib_Pad, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI scePadIsChargingCableConnected() {
    LOG_ERROR(Lib_Pad, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI Func_89C9237E393DA243() {
    LOG_ERROR(Lib_Pad, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI Func_EF103E845B6F0420() {
    LOG_ERROR(Lib_Pad, "(STUBBED) called");
    return ORBIS_OK;
}

void CleanupProcessPad(s32 pid) {
    std::scoped_lock lock{g_pad_mutex};
    g_initialized_pids.erase(pid);
    g_privileged_pids.erase(pid);
    std::erase_if(handle_to_controller_map, [pid](const auto& kv) { return kv.second.pid == pid; });
    std::erase_if(pad_handle_map, [pid](const auto& kv) { return kv.first.pid == pid; });
}

void RegisterLib(HleModuleDefinition& module) {
    static std::once_flag controllers_once;
    std::call_once(controllers_once,
                   [] { Common::Singleton<GameControllers>::Instance()->TryOpenSDLControllers(); });

    auto& lib = module.AddLibrary("libScePad", 1, "libScePad");
    lib.Export<&scePadClose>("6ncge5+l5Qs");
    lib.Export<&scePadConnectPort>("kazv1NzSB8c");
    lib.Export<&scePadDeviceClassGetExtendedInformation>("AcslpN1jHR8");
    lib.Export<&scePadDeviceClassParseData>("IHPqcbc0zCA");
    lib.Export<&scePadDeviceOpen>("d7bXuEBycDI");
    lib.Export<&scePadDisableVibration>("0aziJjRZxqQ");
    lib.Export<&scePadDisconnectDevice>("pnZXireDoeI");
    lib.Export<&scePadDisconnectPort>("9ez71nWSvD0");
    lib.Export<&scePadEnableAutoDetect>("77ooWxGOIVs");
    lib.Export<&scePadEnableExtensionPort>("+cE4Jx431wc");
    lib.Export<&scePadEnableSpecificDeviceClass>("E1KEw5XMGQQ");
    lib.Export<&scePadEnableUsbConnection>("DD-KiRLBqkQ");
    lib.Export<&scePadGetBluetoothAddress>("Q66U8FdrMaw");
    lib.Export<&scePadGetCapability>("qtasqbvwgV4");
    lib.Export<&scePadGetControllerInformation>("gjP9-KQzoUk");
    lib.Export<&scePadGetDataInternal>("Uq6LgTJEmQs");
    lib.Export<&scePadGetDeviceId>("hDgisSGkOgw");
    lib.Export<&scePadGetDeviceInfo>("4rS5zG7RFaM");
    lib.Export<&scePadGetExtControllerInformation>("hGbf2QTBmqc");
    lib.Export<&scePadGetExtensionUnitInfo>("1DmZjZAuzEM");
    lib.Export<&scePadGetFeatureReport>("PZSoY8j0Pko");
    lib.Export<&scePadGetHandle>("u1GRHp+oWoY");
    lib.Export<&scePadGetIdleCount>("kiA9bZhbnAg");
    lib.Export<&scePadGetInfo>("1Odcw19nADw");
    lib.Export<&scePadGetInfoByPortType>("4x5Im8pr0-4");
    lib.Export<&scePadGetLicenseControllerInformation>("vegw8qax5MI");
    lib.Export<&scePadGetMotionSensorPosition>("WPIB7zBWxVE");
    lib.Export<&scePadGetMotionTimerUnit>("k4+nDV9vbT0");
    lib.Export<&scePadGetSphereRadius>("do-JDWX+zRs");
    lib.Export<&scePadGetVersionInfo>("QuOaoOcSOw0");
    lib.Export<&scePadInit>("hv1luiJrqQM");
    lib.Export<&scePadIsBlasterConnected>("bi0WNvZ1nug");
    lib.Export<&scePadIsDS4Connected>("mEC+xJKyIjQ");
    lib.Export<&scePadIsLightBarBaseBrightnessControllable>("d2Qk-i8wGak");
    lib.Export<&scePadIsMoveConnected>("4y9RNPSBsqg");
    lib.Export<&scePadIsMoveReproductionModel>("9e56uLgk5y0");
    lib.Export<&scePadIsValidHandle>("pFTi-yOrVeQ");
    lib.Export<&scePadMbusInit>("CfwUlQtCFi4");
    lib.Export<&scePadMbusTerm>("s7CvzS+9ZIs");
    lib.Export<&scePadOpen>("xk0AcarP3V4");
    lib.Export<&scePadOpenExt>("WFIiSfXGUq8");
    lib.Export<&scePadOpenExt2>("71E9e6n+2R8");
    lib.Export<&scePadOutputReport>("DrUu8cPrje8");
    lib.Export<&scePadRead>("q1cHNfGycLI");
    lib.Export<&scePadReadBlasterForTracker>("fm1r2vv5+OU");
    lib.Export<&scePadReadExt>("QjwkT2Ycmew");
    lib.Export<&scePadReadForTracker>("2NhkFTRnXHk");
    lib.Export<&scePadReadHistory>("3u4M8ck9vJM");
    lib.Export<&scePadReadState>("YndgXqQVV7c");
    lib.Export<&scePadReadStateExt>("5Wf4q349s+Q");
    lib.Export<&scePadResetLightBar>("DscD1i9HX1w");
    lib.Export<&scePadResetLightBarAll>("+4c9xRLmiXQ");
    lib.Export<&scePadResetLightBarAllByPortType>("+Yp6+orqf1M");
    lib.Export<&scePadResetOrientation>("rIZnR6eSpvk");
    lib.Export<&scePadResetOrientationForTracker>("jbAqAvLEP4A");
    lib.Export<&scePadSetAngularVelocityBiasCorrectionState>("KLmYx9ij2h0");
    lib.Export<&scePadSetAngularVelocityDeadbandState>("r44mAxdSG+U");
    lib.Export<&scePadSetAutoPowerOffCount>("ew647HuKi2Y");
    lib.Export<&scePadSetButtonRemappingInfo>("MbTt1EHYCTg");
    lib.Export<&scePadSetConnection>("MLA06oNfF+4");
    lib.Export<&scePadSetExtensionReport>("bsbHFI0bl5s");
    lib.Export<&scePadSetFeatureReport>("xqgVCEflEDY");
    lib.Export<&scePadSetForceIntercepted>("lrjFx4xWnY8");
    lib.Export<&scePadSetLightBar>("RR4novUEENY");

    lib.Export<&scePadSetLightBarBaseBrightness>("dhQXEvmrVNQ");
    lib.Export<&scePadSetLightBarBlinking>("etaQhgPHDRY");
    lib.Export<&scePadSetLightBarForTracker>("iHuOWdvQVpg");
    lib.Export<&scePadSetLoginUserNumber>("o-6Y99a8dKU");
    lib.Export<&scePadSetMotionSensorState>("clVvL4ZDntw");
    lib.Export<&scePadSetProcessFocus>("flYYxek1wy8");
    lib.Export<&scePadSetProcessPrivilege>("DmBx8K+jDWw");
    lib.Export<&scePadSetProcessPrivilegeOfButtonRemapping>("FbxEpTRDou8");
    lib.Export<&scePadSetShareButtonMaskForRemotePlay>("yah8Bk4TcYY");
    lib.Export<&scePadSetTiltCorrectionState>("vDLMoJLde8I");
    lib.Export<&scePadSetUserColor>("z+GEemoTxOo");
    lib.Export<&scePadSetVibration>("yFVnOdGxvZY");
    lib.Export<&scePadSetVibrationForce>("8BOObG94-tc");
    lib.Export<&scePadSetVrTrackingMode>("--jrY4SHfm8");
    lib.Export<&scePadShareOutputData>("zFJ35q3RVnY");
    lib.Export<&scePadStartRecording>("80XdmVYsNPA");
    lib.Export<&scePadStopRecording>("gAHvg6JPIic");
    lib.Export<&scePadSwitchConnection>("Oi7FzRWFr0Y");
    lib.Export<&scePadVertualDeviceAddDevice>("0MB5x-ieRGI");
    lib.Export<&scePadVirtualDeviceAddDevice>("N7tpsjWQ87s");
    lib.Export<&scePadVirtualDeviceDeleteDevice>("PFec14-UhEQ");
    lib.Export<&scePadVirtualDeviceDisableButtonRemapping>("pjPCronWdxI");
    lib.Export<&scePadVirtualDeviceGetRemoteSetting>("LKXfw7VJYqg");
    lib.Export<&scePadVirtualDeviceInsertData>("IWOyO5jKuZg");
    lib.Export<&Func_298D21481F94C9FA>("KY0hSB+Uyfo");
    lib.Export<&scePadIsChargingCableConnected>("UeUUvNOgXKU");
    lib.Export<&Func_89C9237E393DA243>("ickjfjk9okM");
    lib.Export<&Func_EF103E845B6F0420>("7xA+hFtvBCA");
};

} // namespace Libraries::Pad
