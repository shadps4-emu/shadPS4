// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "common/logging/log.h"
#include "core/file_sys/devices/devact_device.h"
#include "core/libraries/kernel/orbis_error.h"

namespace Core::Devices {

std::shared_ptr<BaseDevice> DevactDevice::Create(u32, const char*, s32, u16) {
    return std::make_shared<DevactDevice>();
}

KernelError DevactDevice::ioctl(u32 cmd, void* args) {
    switch (cmd) {
    case GetExpirationStatus: {
        if (args == nullptr) {
            return KernelError::Fault;
        }
        auto* req = static_cast<StatusArgs*>(args);
        req->valid = 1;
        req->mode = 0;
        req->result = ORBIS_OK;
        return KernelError::Ok;
    }
    case CheckActivationStatus: {
        if (args == nullptr) {
            return KernelError::Fault;
        }
        auto* req = static_cast<ActivationCheckArgs*>(args);
        req->result = ORBIS_OK;
        return KernelError::Ok;
    }
    default:
        LOG_WARNING(Kernel_Fs, "Unhandled /dev/devact ioctl cmd={:#x}", cmd);
        return KernelError::NotTy;
    }
}

} // namespace Core::Devices
