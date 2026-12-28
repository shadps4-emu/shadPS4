// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <memory>
#include "core/file_sys/devices/base_device.h"

namespace Core::Devices {

class DipswDevice final : public BaseDevice {
public:
    static std::shared_ptr<BaseDevice> Create(u32 handle, const char*, s32, u16);
    static s32 CheckBit(u16 index);
    explicit DipswDevice() = default;
    ~DipswDevice() override = default;

    enum DipswIoctl : u32 {
        Initialize = 0x20008800,
        SetDipsw = 0x80028801,
        UnsetDipsw = 0x80028802,
        CheckDipsw = 0xc0088803,
        ReadData = 0x80108804,
        WriteData = 0x80108805,
        IsDevMode = 0x40048806,
        ReadMask = 0x8010880a,
    };

    struct CheckDipswArgs {
        u16 index;
        u16 pad;
        s32 value;
    };

    struct DataArgs {
        void* buf;
        u64 size;
    };

    KernelError ioctl(u32 cmd, void* args) override;
};

} // namespace Core::Devices
