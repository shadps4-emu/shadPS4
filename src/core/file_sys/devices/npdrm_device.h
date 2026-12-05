// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <memory>
#include "core/file_sys/devices/base_device.h"

namespace Core::Devices {

class NpdrmDevice final : public BaseDevice {
public:
    static std::shared_ptr<BaseDevice> Create(u32 handle, const char*, s32, u16);

    explicit NpdrmDevice() = default;
    ~NpdrmDevice() override = default;

    enum NpdrmIoctl : u32 {
        GetStatus = 0xc0044e05,
        GetOpenPsId = 0xc0144e10,
    };

    struct StatusArgs {
        s32 result;
    };
    static_assert(sizeof(StatusArgs) == 4);

    struct GetOpenPsIdArgs {
        std::array<u8, 16> psid;
        s32 result;
    };
    static_assert(sizeof(GetOpenPsIdArgs) == 20);

    s32 ioctl(u32 cmd, void* args) override;
};

} // namespace Core::Devices
