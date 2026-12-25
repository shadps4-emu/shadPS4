// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <array>
#include <cstddef>
#include <cstring>
#include <filesystem>
#include <mutex>
#include <unordered_map>
#include <vector>

#include "common/logging/log.h"
#include "common/singleton.h"
#include "core/emulator_settings.h"
#include "core/kernel/dynlib.h"
#include "core/libraries/kernel/ipmi.h"
#include "core/libraries/kernel/kernel.h"
#include "core/libraries/kernel/mbus.h"
#include "core/libraries/kernel/orbis_error.h"
#include "core/libraries/pad/pad.h"
#include "core/libraries/system/userservice.h"
#include "input/controller.h"

namespace Libraries::Kernel {

namespace {

std::mutex g_mbus_mutex;
std::unordered_map<s32, bool> g_mbus_event_observers;
std::unordered_map<s32, u32> g_mbus_scratch_event_masks;
std::unordered_map<u64, s32> g_mbus_device_users;
std::unordered_map<u64, u32> g_mbus_device_scratch;
u32 g_mbus_auto_login_mode = 0;

void BroadcastMbusEvent(u32 event_id, u64 device_id, s32 bus_type, s32 device_type, s32 user_id) {
    std::array<u8, 0x30> ev{};
    std::memcpy(ev.data() + 0x00, &event_id, sizeof(event_id));
    std::memcpy(ev.data() + 0x08, &device_id, sizeof(device_id));
    std::memcpy(ev.data() + 0x10, &bus_type, sizeof(bus_type));
    std::memcpy(ev.data() + 0x14, &device_type, sizeof(device_type));
    std::memcpy(ev.data() + 0x1c, &user_id, sizeof(user_id));
    BroadcastIpmiServiceMessage("SceMbusIpc", 1U, ev);
}

} // namespace

void CleanupProcessMbusIpmi(s32 pid) {
    std::scoped_lock lk{g_mbus_mutex};
    g_mbus_event_observers.erase(pid);
    g_mbus_scratch_event_masks.erase(pid);
}

void RegisterMbusIpmiService() {
    RegisterIpmiServiceHandler(
        "SceMbusIpc",
        [](u32 method_id, std::span<const IpmiDataInfo> in_data, std::span<IpmiBufferInfo> out_buf,
           s32* out_op_ret) -> s32 {
            constexpr u32 kDeviceInfoSize = 0x100;
            // Bus type 4/5 are RemotePlay/SharePlay in libScePsm; 1 is local USB.
            constexpr s32 kBusTypeUsb = 1;
            constexpr s32 kDeviceTypePad = 2;
            constexpr u16 kSonyVid = 0x054c;
            constexpr u16 kDs4Pid = 0x09cc;
            constexpr s32 kMbusErrNotFound = static_cast<s32>(0x809b0082);

            const auto resolve_device_user = [](u64 device_id, s32 ctrl_user_id) -> s32 {
                {
                    std::scoped_lock lk{g_mbus_mutex};
                    if (const auto it = g_mbus_device_users.find(device_id);
                        it != g_mbus_device_users.end()) {
                        return it->second;
                    }
                }
                const bool system_user_service_lle =
                    Core::PrimaryProc().process_type == ORBIS_KERNEL_PROCESS_TYPE_SYSTEM &&
                    std::filesystem::exists(EmulatorSettings.GetSysModulesDir() /
                                            "libSceUserService.sprx");
                if (system_user_service_lle) {
                    return Libraries::UserService::ORBIS_USER_SERVICE_USER_ID_INVALID;
                }
                // Valid user IDs require top nibble 0x1..0x3; otherwise report unassigned (-1).
                const u32 uid_prefix = static_cast<u32>(ctrl_user_id) & 0xf0000000U;
                return (uid_prefix == 0x10000000U || uid_prefix == 0x20000000U ||
                        uid_prefix == 0x30000000U)
                           ? ctrl_user_id
                           : Libraries::UserService::ORBIS_USER_SERVICE_USER_ID_INVALID;
            };

            const auto fill_device_info = [&](u64 device_id, s32 user_id,
                                              const Input::GameController* ctrl, u8* dst) {
                u32 scratch = 0;
                {
                    std::scoped_lock lk{g_mbus_mutex};
                    if (const auto it = g_mbus_device_scratch.find(device_id);
                        it != g_mbus_device_scratch.end()) {
                        scratch = it->second;
                    }
                }
                u32 charge_status = 2;
                u32 battery_level = 100;
                if (ctrl != nullptr) {
                    const SDL_PowerState power =
                        ctrl->m_power_state.load(std::memory_order_relaxed);
                    const int percent = ctrl->m_battery_percent.load(std::memory_order_relaxed);
                    switch (power) {
                    case SDL_POWERSTATE_ON_BATTERY:
                        if (percent >= 0) {
                            charge_status = 0;
                            battery_level = static_cast<u32>(std::clamp(percent, 0, 100));
                        } else {
                            charge_status = 4;
                            battery_level = 0;
                        }
                        break;
                    case SDL_POWERSTATE_CHARGING:
                        charge_status = 1;
                        battery_level =
                            percent >= 0 ? static_cast<u32>(std::clamp(percent, 0, 100)) : 0;
                        break;
                    case SDL_POWERSTATE_CHARGED:
                    case SDL_POWERSTATE_NO_BATTERY:
                        charge_status = 2;
                        battery_level = 100;
                        break;
                    default:
                        charge_status = 4;
                        battery_level = 0;
                        break;
                    }
                }
                std::array<u8, kDeviceInfoSize> info{};
                constexpr u32 kNumFunctions = 1;
                std::memcpy(info.data() + 0x00, &device_id, sizeof(device_id));
                std::memcpy(info.data() + 0x08, &kBusTypeUsb, sizeof(kBusTypeUsb));
                std::memcpy(info.data() + 0x0c, &kDeviceTypePad, sizeof(kDeviceTypePad));
                // Function entry 0 at +0x18 (16 bytes): type=0 (Pad), sub_type=0, state=0 (active).
                std::memcpy(info.data() + 0x14, &kNumFunctions, sizeof(kNumFunctions));
                std::memcpy(info.data() + 0xc8, &user_id, sizeof(user_id));
                std::memcpy(info.data() + 0xd8, &charge_status, sizeof(charge_status));
                std::memcpy(info.data() + 0xdc, &battery_level, sizeof(battery_level));
                std::memcpy(info.data() + 0xe0, &scratch, sizeof(scratch));
                std::memcpy(info.data() + 0xe4, &kSonyVid, sizeof(kSonyVid));
                std::memcpy(info.data() + 0xe6, &kDs4Pid, sizeof(kDs4Pid));
                std::memcpy(dst, info.data(), kDeviceInfoSize);
            };

            switch (method_id) {
            case 0xce110004: { // sceMbusBindDeviceWithUserId
                struct BindRequest {
                    u64 device_id;
                    s32 user_id;
                    s32 pid;
                } req{};
                if (!IpmiReadIn(in_data, 0, req)) {
                    return IpmiSetOpRet(out_op_ret, ORBIS_KERNEL_ERROR_EINVAL);
                }
                {
                    std::scoped_lock lk{g_mbus_mutex};
                    g_mbus_device_users[req.device_id] = req.user_id;
                }
                if (req.device_id >= Libraries::Pad::ORBIS_PAD_DEVICE_ID_BASE &&
                    req.device_id < Libraries::Pad::ORBIS_PAD_DEVICE_ID_BASE + 4) {
                    const size_t slot = static_cast<size_t>(
                        req.device_id - Libraries::Pad::ORBIS_PAD_DEVICE_ID_BASE);
                    auto& controllers = *Common::Singleton<Input::GameControllers>::Instance();
                    if (auto* ctrl = controllers[slot]; ctrl != nullptr) {
                        ctrl->user_id = req.user_id;
                    }
                }
                constexpr u32 kMbusEventDeviceOwnerChanged = 0x10;
                BroadcastMbusEvent(kMbusEventDeviceOwnerChanged, req.device_id, kBusTypeUsb,
                                   kDeviceTypePad, req.user_id);
                return IpmiSetOpRet(out_op_ret, ORBIS_OK);
            }
            case 0xce11001d: { // sceMbusGetDeviceInfo_
                struct GetDeviceInfoRequest {
                    u64 device_id;
                    s32 pid;
                    u32 pad;
                } req{};
                if (out_buf.empty() || out_buf[0].data == nullptr ||
                    out_buf[0].capacity < kDeviceInfoSize || !IpmiReadIn(in_data, 0, req)) {
                    return IpmiSetOpRet(out_op_ret, ORBIS_KERNEL_ERROR_EINVAL);
                }
                if (req.device_id < Libraries::Pad::ORBIS_PAD_DEVICE_ID_BASE ||
                    req.device_id >= Libraries::Pad::ORBIS_PAD_DEVICE_ID_BASE + 4) {
                    return IpmiSetOpRet(out_op_ret, kMbusErrNotFound);
                }
                const size_t slot =
                    static_cast<size_t>(req.device_id - Libraries::Pad::ORBIS_PAD_DEVICE_ID_BASE);
                auto& controllers = *Common::Singleton<Input::GameControllers>::Instance();
                auto* ctrl = controllers[slot];
                if (ctrl == nullptr || !ctrl->ReadState().connected) {
                    return IpmiSetOpRet(out_op_ret, kMbusErrNotFound);
                }
                const s32 user_id = resolve_device_user(req.device_id, ctrl->user_id);
                fill_device_info(req.device_id, user_id, ctrl, static_cast<u8*>(out_buf[0].data));
                out_buf[0].out_size = kDeviceInfoSize;
                return IpmiSetOpRet(out_op_ret, ORBIS_OK);
            }
            case 0xce110020: { // sceMbusUserLogin
                struct UserEventRequest {
                    s32 user_id;
                    s32 pid;
                } req{};
                if (!IpmiReadIn(in_data, 0, req)) {
                    return IpmiSetOpRet(out_op_ret, ORBIS_KERNEL_ERROR_EINVAL);
                }
                return IpmiSetOpRet(out_op_ret, ORBIS_OK);
            }
            case 0xce110021: { // sceMbusUserLogout
                struct UserEventRequest {
                    s32 user_id;
                    s32 pid;
                } req{};
                if (!IpmiReadIn(in_data, 0, req)) {
                    return IpmiSetOpRet(out_op_ret, ORBIS_KERNEL_ERROR_EINVAL);
                }
                auto& controllers = *Common::Singleton<Input::GameControllers>::Instance();
                std::vector<u64> unbound_devices;
                {
                    std::scoped_lock lk{g_mbus_mutex};
                    for (auto& [dev_id, uid] : g_mbus_device_users) {
                        if (uid == req.user_id) {
                            uid = Libraries::UserService::ORBIS_USER_SERVICE_USER_ID_INVALID;
                            unbound_devices.push_back(dev_id);
                            if (dev_id >= Libraries::Pad::ORBIS_PAD_DEVICE_ID_BASE &&
                                dev_id < Libraries::Pad::ORBIS_PAD_DEVICE_ID_BASE + 4) {
                                const size_t slot = static_cast<size_t>(
                                    dev_id - Libraries::Pad::ORBIS_PAD_DEVICE_ID_BASE);
                                if (auto* ctrl = controllers[slot]; ctrl != nullptr) {
                                    ctrl->user_id =
                                        Libraries::UserService::ORBIS_USER_SERVICE_USER_ID_INVALID;
                                }
                            }
                        }
                    }
                }
                constexpr u32 kMbusEventDeviceOwnerChanged = 0x10;
                for (const u64 dev_id : unbound_devices) {
                    BroadcastMbusEvent(kMbusEventDeviceOwnerChanged, dev_id, kBusTypeUsb,
                                       kDeviceTypePad,
                                       Libraries::UserService::ORBIS_USER_SERVICE_USER_ID_INVALID);
                }
                return IpmiSetOpRet(out_op_ret, ORBIS_OK);
            }
            case 0xce110028: { // sceMbusGetDeviceInfoByCondition_
                struct MbusConditionRequest {
                    u64 device_id;
                    s32 bus_type;
                    s32 device_type;
                    std::array<u8, 0xb8> pad0;
                    s32 user_id;
                    std::array<u8, 0x34> pad1;
                    u32 flags;
                    u32 max_count;
                };
                static_assert(offsetof(MbusConditionRequest, user_id) == 0xc8);
                static_assert(offsetof(MbusConditionRequest, max_count) == 0x104);
                MbusConditionRequest req{};
                if (out_buf.size() < 3 || out_buf[0].data == nullptr ||
                    !IpmiReadIn(in_data, 0, req)) {
                    return IpmiSetOpRet(out_op_ret, ORBIS_KERNEL_ERROR_EINVAL);
                }
                const u32 max_count = std::min(
                    req.max_count, static_cast<u32>(out_buf[0].capacity / kDeviceInfoSize));
                auto& controllers = *Common::Singleton<Input::GameControllers>::Instance();
                auto* dst = static_cast<u8*>(out_buf[0].data);
                u32 count = 0;
                for (u32 i = 0; i < 4 && count < max_count; ++i) {
                    auto* ctrl = controllers[i];
                    if (ctrl == nullptr || !ctrl->ReadState().connected) {
                        continue;
                    }
                    const u64 device_id = Libraries::Pad::ORBIS_PAD_DEVICE_ID_BASE + i;
                    const s32 user_id = resolve_device_user(device_id, ctrl->user_id);
                    if ((req.device_id != ~0ULL && req.device_id != device_id) ||
                        (req.bus_type != -1 && req.bus_type != kBusTypeUsb) ||
                        (req.device_type != -1 && req.device_type != kDeviceTypePad) ||
                        (req.user_id != -1 && req.user_id != user_id)) {
                        continue;
                    }
                    fill_device_info(device_id, user_id, ctrl,
                                     dst + static_cast<size_t>(count) * kDeviceInfoSize);
                    ++count;
                }
                out_buf[0].out_size = count * kDeviceInfoSize;
                const u32 zero = 0;
                IpmiWriteOut(out_buf, 1, count);
                IpmiWriteOut(out_buf, 2, zero);
                return IpmiSetOpRet(out_op_ret, static_cast<s32>(count));
            }
            case 0xce11002e: { // sceMbusSetScratchData
                struct ScratchDataRequest {
                    u64 device_id;
                    u32 data;
                    u32 flags;
                    s32 pid;
                    u32 pad;
                } req{};
                if (!IpmiReadIn(in_data, 0, req)) {
                    return IpmiSetOpRet(out_op_ret, ORBIS_KERNEL_ERROR_EINVAL);
                }
                {
                    std::scoped_lock lk{g_mbus_mutex};
                    g_mbus_device_scratch[req.device_id] = req.data;
                }
                return IpmiSetOpRet(out_op_ret, ORBIS_OK);
            }
            case 0xce110029: { // PollEvents
                if (out_buf.empty()) {
                    return IpmiSetOpRet(out_op_ret, ORBIS_KERNEL_ERROR_EINVAL);
                }
                out_buf[0].out_size = 0;
                return IpmiSetOpRet(out_op_ret, 0);
            }
            case 0xce11002a: { // RegisterEventObserver
                s32 pid = 0;
                if (!IpmiReadIn(in_data, 0, pid)) {
                    return IpmiSetOpRet(out_op_ret, ORBIS_KERNEL_ERROR_EINVAL);
                }
                {
                    std::scoped_lock lk{g_mbus_mutex};
                    g_mbus_event_observers[pid] = true;
                }
                return IpmiSetOpRet(out_op_ret, ORBIS_OK);
            }
            case 0xce11002f: { // sceMbusSetScratchDataUpdatedEventMask
                struct ScratchMaskArgs {
                    u32 mask;
                    s32 pid;
                } args{};
                if (!IpmiReadIn(in_data, 0, args)) {
                    return IpmiSetOpRet(out_op_ret, ORBIS_KERNEL_ERROR_EINVAL);
                }
                {
                    std::scoped_lock lk{g_mbus_mutex};
                    g_mbus_scratch_event_masks[args.pid] = args.mask;
                }
                return IpmiSetOpRet(out_op_ret, ORBIS_OK);
            }
            case 0xce11003c: { // sceMbusSetAutoLoginMode
                u32 mode = 0;
                if (!IpmiReadIn(in_data, 0, mode)) {
                    return IpmiSetOpRet(out_op_ret, ORBIS_KERNEL_ERROR_EINVAL);
                }
                // SceSysCore maps raw mode 0 -> 2, non-zero -> 1 and rejects conflicting resets.
                const u32 mapped_mode = (mode == 0) ? 2U : 1U;
                std::scoped_lock lk{g_mbus_mutex};
                if (g_mbus_auto_login_mode != 0 && g_mbus_auto_login_mode != mapped_mode) {
                    return IpmiSetOpRet(out_op_ret, static_cast<s32>(0x809b00ff));
                }
                g_mbus_auto_login_mode = mapped_mode;
                return IpmiSetOpRet(out_op_ret, ORBIS_OK);
            }
            default:
                LOG_WARNING(Lib_Kernel, "IPMI SceMbusIpc unhandled method={:#x} (in={}, out={})",
                            method_id, in_data.size(), out_buf.size());
                return IpmiSetOpRet(out_op_ret, ORBIS_KERNEL_ERROR_ENOSYS);
            }
        });
}

} // namespace Libraries::Kernel
