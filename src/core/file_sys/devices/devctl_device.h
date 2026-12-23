// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <memory>
#include "core/file_sys/devices/base_device.h"

namespace Core::Devices {

class DevctlDevice final : public BaseDevice {
public:
    static std::shared_ptr<BaseDevice> Create(u32 handle, const char*, s32 flags, u16);

    explicit DevctlDevice(bool is_nonblock) : m_is_nonblock(is_nonblock) {}
    ~DevctlDevice() override = default;

    s64 read(void* buf, u64 nbytes) override;
    KernelError ioctl(u32 cmd, void* args) override;
    bool IsReadReady() const override {
        return false;
    }

private:
    bool m_is_nonblock;
};

} // namespace Core::Devices
