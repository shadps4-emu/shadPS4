// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "common/logging/log.h"
#include "core/file_sys/devices/devact_device.h"
#include "core/libraries/kernel/orbis_error.h"

namespace Core::Devices {

std::shared_ptr<BaseDevice> DevactDevice::Create(u32, const char*, s32, u16) {
    return std::make_shared<DevactDevice>();
}

s32 DevactDevice::ioctl(u32 cmd, void* args) {
    switch (cmd) {
    case GetExpirationStatus: {
        if (args == nullptr) {
            return ORBIS_KERNEL_ERROR_EFAULT;
        }
        auto* req = static_cast<StatusArgs*>(args);
        req->valid = 1;
        req->mode = 0;
        req->result = ORBIS_OK;
        return ORBIS_OK;
    }
    case CheckActivationStatus: {
        if (args == nullptr) {
            return ORBIS_KERNEL_ERROR_EFAULT;
        }
        auto* req = static_cast<ActivationCheckArgs*>(args);
        req->result = ORBIS_OK;
        return ORBIS_OK;
    }
    default:
        LOG_WARNING(Kernel_Fs, "Unhandled /dev/devact ioctl cmd={:#x}", cmd);
        return ORBIS_KERNEL_ERROR_ENOTTY;
    }
}

} // namespace Core::Devices
