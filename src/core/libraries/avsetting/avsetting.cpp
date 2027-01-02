// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <chrono>
#include <thread>

#include "core/libraries/avsetting/avsetting.h"
#include "core/libraries/kernel/orbis_error.h"
#include "core/libraries/kernel/process.h"
#include "core/libraries/kernel/threads/pthread.h"
#include "core/libraries/libs.h"

namespace Libraries::AvSetting {

s32 PS4_SYSV_ABI sceAvSettingIsSupportedVideoOutModeByHdmiMonitorInfo(const void*, const void*) {
    return 1;
}

s32 PS4_SYSV_ABI sceAvSettingIsSuspendedProcessOutputModeAvailable(s32, s32) {
    return 1;
}

s32 PS4_SYSV_ABI sceAvSettingIsSuspendedProcessOutputModeAvailable2(s32, s32, u32* out_cause) {
    if (out_cause != nullptr) {
        *out_cause = 0;
    }
    return 1;
}

s32 PS4_SYSV_ABI sceAvSettingWaitCallback(s32, u32, u32* timeout_us) {
    using Clock = std::chrono::steady_clock;
    constexpr auto kChunk = std::chrono::milliseconds(10);
    if (timeout_us == nullptr) {
        while (!Kernel::IsCurrentProcessTerminating()) {
            Kernel::ScopedSafeSuspend safe_suspend;
            std::this_thread::sleep_for(kChunk);
        }
        return ORBIS_KERNEL_ERROR_ETIMEDOUT;
    }
    const auto deadline = Clock::now() + std::chrono::microseconds(*timeout_us);
    while (!Kernel::IsCurrentProcessTerminating()) {
        const auto now = Clock::now();
        if (now >= deadline) {
            break;
        }
        const auto remaining = deadline - now;
        Kernel::ScopedSafeSuspend safe_suspend;
        std::this_thread::sleep_for(
            std::min(remaining, std::chrono::duration_cast<Clock::duration>(kChunk)));
    }
    return ORBIS_KERNEL_ERROR_ETIMEDOUT;
}

s32 PS4_SYSV_ABI sceAvSettingCheckCallback(s32, u32) {
    return ORBIS_KERNEL_ERROR_EAGAIN;
}

void RegisterLib(HleModuleDefinition& module) {
    auto& lib = module.AddLibrary("libSceAvSetting", 1, "libSceAvSetting");
    lib.Export<&sceAvSettingIsSupportedVideoOutModeByHdmiMonitorInfo>("Ej9YiEmOWVE");
    lib.Export<&sceAvSettingIsSuspendedProcessOutputModeAvailable>("twiNZBeuppA");
    lib.Export<&sceAvSettingIsSuspendedProcessOutputModeAvailable2>("GUna2W6TBG4");
    lib.Export<&sceAvSettingWaitCallback>("PSHaxUsfYg8");
    lib.Export<&sceAvSettingCheckCallback>("aKw9uBmZjpw");
}

} // namespace Libraries::AvSetting
