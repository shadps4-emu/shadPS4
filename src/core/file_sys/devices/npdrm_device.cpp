// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "common/logging/log.h"
#include "core/file_sys/devices/npdrm_device.h"
#include "core/libraries/kernel/ipc.h"
#include "core/libraries/kernel/orbis_error.h"

namespace Core::Devices {

std::shared_ptr<BaseDevice> NpdrmDevice::Create(u32, const char*, s32, u16) {
    return std::make_shared<NpdrmDevice>();
}

s32 NpdrmDevice::ioctl(u32 cmd, void* args) {
    switch (cmd) {
    case GetStatus: {
        if (args == nullptr) {
            return ORBIS_KERNEL_ERROR_EFAULT;
        }
        auto* req = static_cast<StatusArgs*>(args);
        req->result = ORBIS_OK;
        return ORBIS_OK;
    }
    case GetOpenPsId: {
        if (args == nullptr) {
            return ORBIS_KERNEL_ERROR_EFAULT;
        }
        auto* req = static_cast<GetOpenPsIdArgs*>(args);
        req->psid = Libraries::Kernel::GetPersistentOpenPsId();
        req->result = ORBIS_OK;
        return ORBIS_OK;
    }
    default:
        LOG_WARNING(Kernel_Fs, "Unhandled /dev/npdrm ioctl cmd={:#x}", cmd);
        return ORBIS_KERNEL_ERROR_ENOTTY;
    }
}

} // namespace Core::Devices
