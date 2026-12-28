// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include "common/types.h"

namespace Libraries {
struct HleModuleDefinition;
}

namespace Libraries::AvSetting {

s32 PS4_SYSV_ABI sceAvSettingIsSupportedVideoOutModeByHdmiMonitorInfo(const void* monitor_info,
                                                                      const void* video_out_mode);
s32 PS4_SYSV_ABI sceAvSettingIsSuspendedProcessOutputModeAvailable(s32 device_id, s32 pid);
s32 PS4_SYSV_ABI sceAvSettingIsSuspendedProcessOutputModeAvailable2(s32 device_id, s32 pid,
                                                                    u32* out_cause);
s32 PS4_SYSV_ABI sceAvSettingWaitCallback(s32 handle, u32 flags, u32* timeout_us);
s32 PS4_SYSV_ABI sceAvSettingCheckCallback(s32 handle, u32 flags);

void RegisterLib(HleModuleDefinition& module);

} // namespace Libraries::AvSetting
