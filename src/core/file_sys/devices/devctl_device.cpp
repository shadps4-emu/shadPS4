// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "core/file_sys/devices/devctl_device.h"
#include "core/libraries/kernel/file_system.h"
#include "core/libraries/kernel/orbis_error.h"

namespace Core::Devices {

std::shared_ptr<BaseDevice> DevctlDevice::Create(u32, const char*, s32 flags, u16) {
    const bool is_nonblock = (flags & Libraries::Kernel::ORBIS_KERNEL_O_NONBLOCK) != 0;
    return std::make_shared<DevctlDevice>(is_nonblock);
}

s64 DevctlDevice::read(void* buf, u64 nbytes) {
    if (m_is_nonblock) {
        return ORBIS_KERNEL_ERROR_EAGAIN;
    }
    return 0;
}

KernelError DevctlDevice::ioctl(u32 cmd, void* args) {
    constexpr u32 Fionbio = 0x8004667e;
    if (cmd == Fionbio) {
        if (args == nullptr) {
            return KernelError::Fault;
        }
        m_is_nonblock = (*static_cast<const s32*>(args) != 0);
        return KernelError::Ok;
    }
    return KernelError::NotTy;
}

} // namespace Core::Devices
