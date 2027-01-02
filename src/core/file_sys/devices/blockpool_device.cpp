// SPDX-FileCopyrightText: Copyright 2026-2027 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "common/logging.h"
#include "core/file_sys/devices/blockpool_device.h"
#include "core/kernel/kernel.h"
#include "core/libraries/kernel/file_system.h"

namespace Core::Devices {

std::shared_ptr<BaseDevice> BlockpoolDevice::Create(u32 handle, const char*, s32, u16) {
    return std::make_shared<BlockpoolDevice>(handle);
}

KernelError BlockpoolDevice::ioctl(u32 cmd, void* args) {
    if (cmd == GetBlockStats) {
        LOG_INFO(Kernel_Fs, "cmd GetBlockStats", cmd);
        auto* memory = Core::Memory::Instance();
        auto& blockpool = memory->GetBlockpool();
        auto* data = reinterpret_cast<BlockStats*>(args);
        *data = blockpool.GetBlockStats();
        return KernelError::Ok;
    }
    if (cmd != PoolExpand) {
        LOG_ERROR(Kernel_Fs, "unexpected cmd {:#x}", cmd);
        return KernelError::NotTy;
    }
    auto* data = reinterpret_cast<PoolExpandArgs*>(args);
    const auto flags = static_cast<MemoryMapFlags>(data->flags);
    if (!Common::Is64KBAligned(data->size) || True(flags & ~MemoryMapFlags::AlignmentMask)) {
        return KernelError::Inval;
    }
    u32 alignment{};
    if (data->flags == 0) {
        alignment = 64_KB;
    } else if (GetMapAlignment(flags) < 16) {
        return KernelError::Inval;
    } else {
        alignment = 1u << GetMapAlignment(flags);
    }
    if (data->size == 0) {
        return KernelError::Ok;
    } else if (data->size >> 63) {
        return KernelError::NoMem;
    }
    const u64 start = std::max<s64>(data->start, 0);
    const u64 end = std::min<s64>(data->end, 0x1000000000);
    auto* memory = Core::Memory::Instance();
    auto& blockpool = memory->GetBlockpool();
    auto& dmem = memory->GetDmemManager();
    PAddr dmem_addr;
    if (dmem.Allocate(start, end, data->size, alignment, 3, &dmem_addr) != KernelError::Ok) {
        return KernelError::NoMem;
    }
    blockpool.Expand(dmem_addr, data->size);
    data->start = dmem_addr;
    return KernelError::Ok;
}

s32 BlockpoolDevice::fstat(Libraries::Kernel::OrbisKernelStat* sb) {
    std::memset(sb, 0, sizeof(*sb));
    sb->st_blksize = 0x10000;
    sb->st_mode = 0xb000;
    auto* memory = Core::Memory::Instance();
    auto& blockpool = memory->GetBlockpool();
    sb->st_blocks = blockpool.GetBlockStats().available_cached_blocks * 2;
    return 0;
}

} // namespace Core::Devices
