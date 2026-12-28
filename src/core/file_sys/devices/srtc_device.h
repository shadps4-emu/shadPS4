// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <memory>
#include "core/file_sys/devices/base_device.h"

namespace Core::Devices {

class SrtcDevice final : public BaseDevice {
public:
    static std::shared_ptr<BaseDevice> Create(u32 handle, const char*, s32, u16);

    explicit SrtcDevice() = default;
    ~SrtcDevice() override = default;

    enum SrtcIoctl : u32 {
        SetTime = 0xc0105301,
        GetRawTime = 0x40105303,
        GetTime = 0x40105305,
        AdjustTime = 0xc0105307,
        GetTimeAlt0 = 0x40105308,
        GetTimeAlt1 = 0x40105309,
        GetTimeAlt2 = 0x4010530b,
        GetTimeAlt3 = 0x4010530c,
    };

    struct TimeArgs {
        u64 value;
        s32 status;
        s32 result;
    };
    static_assert(sizeof(TimeArgs) == 16);

    KernelError ioctl(u32 cmd, void* args) override;
};

} // namespace Core::Devices
