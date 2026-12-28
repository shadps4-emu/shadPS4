// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <mutex>
#include "common/logging/log.h"
#include "core/emulator_settings.h"
#include "core/file_sys/devices/gbase_device.h"

namespace Core::Devices {

namespace {

std::mutex g_gbase_mutex;
bool g_pstate_initialized = false;
u32 g_memory_pstate = 0;

u32 GetMemoryPstateLocked() {
    if (!g_pstate_initialized) {
        g_memory_pstate = EmulatorSettings.IsNeo() ? 3U : 0U;
        g_pstate_initialized = true;
    }
    return g_memory_pstate;
}

} // namespace

std::shared_ptr<BaseDevice> GbaseDevice::Create(u32, const char*, s32, u16) {
    return std::make_shared<GbaseDevice>();
}

KernelError GbaseDevice::ioctl(u32 cmd, void* args) {
    if (args == nullptr) {
        return KernelError::Fault;
    }

    switch (cmd) {
    case SetClock0:
    case SetGpuCu:
    case SetClock1:
    case SetClock2:
    case SetClock3:
    case SetClock4:
    case SetClock5:
    case SetClock6:
        return KernelError::Ok;
    case SetMemoryPstate: {
        std::scoped_lock lk{g_gbase_mutex};
        g_memory_pstate = *static_cast<const u32*>(args);
        g_pstate_initialized = true;
        return KernelError::Ok;
    }
    case GetMemoryPstate: {
        std::scoped_lock lk{g_gbase_mutex};
        *static_cast<u64*>(args) = static_cast<u64>(GetMemoryPstateLocked());
        return KernelError::Ok;
    }
    default:
        LOG_WARNING(Kernel_Fs, "Unhandled /dev/gbase ioctl cmd={:#x}", cmd);
        return KernelError::NotTy;
    }
}

} // namespace Core::Devices
