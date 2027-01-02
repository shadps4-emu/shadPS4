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
        InitCmd = 0xc0044e06,
        FiniCmd = 0xc0044e08,
        CheckDigest = 0xc00c4e0f,
        GetOpenPsId = 0xc0144e10,
        CheckCmd11 = 0xc0104e11,
        ParseRifInfo = 0xc0204e0d,
        DecryptRif = 0xc0204e0e,
    };

    struct StatusArgs {
        s32 result;
    };
    static_assert(sizeof(StatusArgs) == 4);

    struct CheckDigestArgs {
        u32 arg0;
        u32 arg1;
        s32 result;
    };
    static_assert(sizeof(CheckDigestArgs) == 12);

    struct CheckCmd11Args {
        u64 arg0;
        u32 arg1;
        s32 result;
    };
    static_assert(sizeof(CheckCmd11Args) == 16);

    struct GetOpenPsIdArgs {
        std::array<u8, 16> psid;
        s32 result;
    };
    static_assert(sizeof(GetOpenPsIdArgs) == 20);

    struct ParseRifInfoArgs {
        u8* out_info;
        const u8* rif_buf;
        u32 arg2;
        u32 arg3;
        s32 result;
        u32 pad;
    };
    static_assert(sizeof(ParseRifInfoArgs) == 32);

    struct DecryptRifArgs {
        u8* out_key;
        u8* out_info;
        const u8* rif_buf;
        s32 result;
        u32 pad;
    };
    static_assert(sizeof(DecryptRifArgs) == 32);

    KernelError ioctl(u32 cmd, void* args) override;
};

} // namespace Core::Devices
