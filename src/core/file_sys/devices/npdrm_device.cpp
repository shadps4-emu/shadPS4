// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <array>
#include <cstring>
#include "common/logging/log.h"
#include "core/file_sys/devices/npdrm_device.h"
#include "core/libraries/kernel/ipc.h"
#include "core/libraries/kernel/orbis_error.h"

namespace Core::Devices {

namespace {

constexpr size_t RifInfoSize = 0xa8;
constexpr size_t RifKeySize = 0x40;

u16 ReadBe16(const u8* p) {
    return (static_cast<u16>(p[0]) << 8) | static_cast<u16>(p[1]);
}

u64 ReadBe64(const u8* p) {
    u64 val = 0;
    for (int i = 0; i < 8; ++i) {
        val = (val << 8) | static_cast<u64>(p[i]);
    }
    return val;
}

template <typename T>
void WriteLe(u8* dst, size_t offset, T value) {
    std::memcpy(dst + offset, &value, sizeof(T));
}

bool PopulateRifInfo(const u8* rif_buf, u8* out_info) {
    if (rif_buf == nullptr) {
        return false;
    }
    static constexpr std::array<u8, 4> RifMagic{'R', 'I', 'F', '\0'};
    if (std::memcmp(rif_buf, RifMagic.data(), RifMagic.size()) != 0) {
        return false;
    }
    if (out_info == nullptr) {
        return true;
    }

    std::memset(out_info, 0, RifInfoSize);
    const u32 version = ReadBe16(rif_buf + 0x04);
    const u32 unknown06 = ReadBe16(rif_buf + 0x06);
    const u64 account_id = ReadBe64(rif_buf + 0x08);
    const u64 start_time = ReadBe64(rif_buf + 0x10);
    const u64 end_time = ReadBe64(rif_buf + 0x18);
    const u32 sku_flag = ReadBe16(rif_buf + 0x54);
    const u32 flags = ReadBe16(rif_buf + 0x56);

    WriteLe<u32>(out_info, 0x00, version);
    WriteLe<u32>(out_info, 0x04, unknown06);
    WriteLe<u64>(out_info, 0x08, account_id);
    WriteLe<u64>(out_info, 0x10, start_time);
    WriteLe<u64>(out_info, 0x18, end_time);
    WriteLe<u32>(out_info, 0x28, 0x200u);
    WriteLe<u32>(out_info, 0x2c, sku_flag);
    WriteLe<u32>(out_info, 0x30, flags);
    WriteLe<u32>(out_info, 0x34, 0u);
    std::memcpy(out_info + 0x48, rif_buf + 0x20, 0x30);
    return true;
}

} // namespace

std::shared_ptr<BaseDevice> NpdrmDevice::Create(u32, const char*, s32, u16) {
    return std::make_shared<NpdrmDevice>();
}

KernelError NpdrmDevice::ioctl(u32 cmd, void* args) {
    if (args == nullptr) {
        return KernelError::Fault;
    }

    switch (cmd) {
    case GetStatus:
    case InitCmd:
    case FiniCmd: {
        auto* req = static_cast<StatusArgs*>(args);
        req->result = ORBIS_OK;
        return KernelError::Ok;
    }
    case CheckDigest: {
        auto* req = static_cast<CheckDigestArgs*>(args);
        req->result = ORBIS_OK;
        return KernelError::Ok;
    }
    case CheckCmd11: {
        auto* req = static_cast<CheckCmd11Args*>(args);
        req->result = ORBIS_OK;
        return KernelError::Ok;
    }
    case GetOpenPsId: {
        auto* req = static_cast<GetOpenPsIdArgs*>(args);
        req->psid = Libraries::Kernel::GetPersistentOpenPsId();
        req->result = ORBIS_OK;
        return KernelError::Ok;
    }
    case ParseRifInfo: {
        auto* req = static_cast<ParseRifInfoArgs*>(args);
        if (!PopulateRifInfo(req->rif_buf, req->out_info)) {
            req->result = ORBIS_KERNEL_ERROR_EINVAL;
            return KernelError::Ok;
        }
        req->result = ORBIS_OK;
        return KernelError::Ok;
    }
    case DecryptRif: {
        auto* req = static_cast<DecryptRifArgs*>(args);
        if (!PopulateRifInfo(req->rif_buf, req->out_info)) {
            req->result = ORBIS_KERNEL_ERROR_EINVAL;
            return KernelError::Ok;
        }
        if (req->out_key != nullptr) {
            std::memset(req->out_key, 0, RifKeySize);
        }
        req->result = ORBIS_OK;
        return KernelError::Ok;
    }
    default:
        LOG_WARNING(Kernel_Fs, "Unhandled /dev/npdrm ioctl cmd={:#x}", cmd);
        return KernelError::NotTy;
    }
}

} // namespace Core::Devices
