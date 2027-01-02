// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <array>
#include <cstring>
#include <mutex>
#include "common/logging/log.h"
#include "core/emulator_settings.h"
#include "core/file_sys/app_pkg.h"
#include "core/file_sys/devices/dipsw_device.h"
#include "core/libraries/kernel/orbis_error.h"

namespace Core::Devices {

namespace {

constexpr size_t DipswBitmapBytes = 0x20;
constexpr u16 DipswBitCount = 0x100;

std::mutex g_dipsw_mutex;
bool g_dipsw_initialized = false;
std::array<u8, DipswBitmapBytes> g_dipsw_bitmap{};
std::array<u8, DipswBitmapBytes> g_dipsw_data{};

void InitDipswStateLocked() {
    if (g_dipsw_initialized) {
        return;
    }
    g_dipsw_bitmap.fill(0);
    g_dipsw_data.fill(0);
    if (EmulatorSettings.IsDevKit()) {
        g_dipsw_bitmap[0] |= 1U;
    }
    g_dipsw_initialized = true;
}

KernelError CopyFromDipswBuffer(void* args, const std::array<u8, DipswBitmapBytes>& src) {
    if (args == nullptr) {
        return KernelError::Fault;
    }
    const auto* req = static_cast<const DipswDevice::DataArgs*>(args);
    if (req->buf == nullptr && req->size > 0) {
        return KernelError::Fault;
    }
    const u64 copy_len = std::min<u64>(req->size, src.size());
    if (copy_len > 0) {
        std::memcpy(req->buf, src.data(), copy_len);
    }
    return KernelError::Ok;
}

} // namespace

std::shared_ptr<BaseDevice> DipswDevice::Create(u32, const char*, s32, u16) {
    return std::make_shared<DipswDevice>();
}

s32 DipswDevice::CheckBit(u16 index) {
    if (index >= DipswBitCount) {
        return ORBIS_KERNEL_ERROR_EINVAL;
    }
    std::scoped_lock lk{g_dipsw_mutex};
    InitDipswStateLocked();
    return (g_dipsw_bitmap[index >> 3] >> (index & 7)) & 1;
}

KernelError DipswDevice::ioctl(u32 cmd, void* args) {
    std::scoped_lock lk{g_dipsw_mutex};
    InitDipswStateLocked();

    switch (cmd) {
    case Initialize:
        g_dipsw_initialized = false;
        InitDipswStateLocked();
        return KernelError::Ok;
    case SetDipsw:
    case UnsetDipsw: {
        if (args == nullptr) {
            return KernelError::Fault;
        }
        const u16 index = *static_cast<const u16*>(args);
        if (index >= DipswBitCount) {
            return KernelError::Inval;
        }
        const u8 mask = static_cast<u8>(1U << (index & 7));
        if (cmd == SetDipsw) {
            g_dipsw_bitmap[index >> 3] |= mask;
        } else {
            g_dipsw_bitmap[index >> 3] &= static_cast<u8>(~mask);
        }
        return KernelError::Ok;
    }
    case CheckDipsw: {
        if (args == nullptr) {
            return KernelError::Fault;
        }
        auto* req = static_cast<CheckDipswArgs*>(args);
        if (req->index >= DipswBitCount) {
            return KernelError::Inval;
        }
        req->value = (g_dipsw_bitmap[req->index >> 3] >> (req->index & 7)) & 1;
        if (req->index == 2 && req->value == 0 &&
            Core::FileSys::ConsumeVirtualPkgVerifyAllowance()) {
            req->value = 1;
        }
        return KernelError::Ok;
    }
    case ReadData:
        return CopyFromDipswBuffer(args, g_dipsw_data);
    case WriteData: {
        if (args == nullptr) {
            return KernelError::Fault;
        }
        const auto* req = static_cast<const DataArgs*>(args);
        if (req->buf == nullptr && req->size > 0) {
            return KernelError::Fault;
        }
        const u64 copy_len = std::min<u64>(req->size, g_dipsw_data.size());
        if (copy_len > 0) {
            std::memcpy(g_dipsw_data.data(), req->buf, copy_len);
        }
        return KernelError::Ok;
    }
    case IsDevMode:
        if (args == nullptr) {
            return KernelError::Fault;
        }
        *static_cast<u32*>(args) = (g_dipsw_bitmap[0] & 1U) != 0 ? 1U : 0U;
        return KernelError::Ok;
    case ReadMask:
        return CopyFromDipswBuffer(args, g_dipsw_bitmap);
    default:
        LOG_WARNING(Kernel_Fs, "Unhandled /dev/dipsw ioctl {:#x}", cmd);
        return KernelError::NotTy;
    }
}

} // namespace Core::Devices
