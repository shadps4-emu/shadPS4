// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <memory>
#include "core/file_sys/devices/base_device.h"

namespace Core::Devices {

class GbaseDevice final : public BaseDevice {
public:
    static std::shared_ptr<BaseDevice> Create(u32 handle, const char*, s32, u16);

    explicit GbaseDevice() = default;
    ~GbaseDevice() override = default;

    // Verified against libkernel.sprx (sceKernelSetBaseModeClock, sceKernelSetNeoModeClock,
    // sceKernelSetGpuCu, sceKernelSetMemoryPstate, and pstate query @ 0x1da60).
    enum GbaseIoctl : u32 {
        SetClock0 = 0xc0044507,
        SetGpuCu = 0xc0044508,
        SetClock1 = 0xc0044509,
        SetClock2 = 0xc004450a,
        SetClock3 = 0xc004450b,
        SetClock4 = 0xc004450c,
        SetClock5 = 0xc004450d,
        SetClock6 = 0xc004450e,
        SetMemoryPstate = 0xc0044511,
        GetMemoryPstate = 0x40084516,
    };

    KernelError ioctl(u32 cmd, void* args) override;
};

} // namespace Core::Devices
