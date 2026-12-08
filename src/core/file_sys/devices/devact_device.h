// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <memory>
#include "core/file_sys/devices/base_device.h"

namespace Core::Devices {

class DevactDevice final : public BaseDevice {
public:
    static std::shared_ptr<BaseDevice> Create(u32 handle, const char*, s32, u16);

    explicit DevactDevice() = default;
    ~DevactDevice() override = default;

    enum DevactIoctl : u32 {
        GetExpirationStatus = 0x40105303,
        CheckActivationStatus = 0xc010530f,
    };

    struct StatusArgs {
        u64 valid;
        u32 mode;
        s32 result;
    };
    static_assert(sizeof(StatusArgs) == 16);

    struct ActivationCheckArgs {
        u64 flags;
        u32 reserved;
        s32 result;
    };
    static_assert(sizeof(ActivationCheckArgs) == 16);

    KernelError ioctl(u32 cmd, void* args) override;
};

} // namespace Core::Devices
