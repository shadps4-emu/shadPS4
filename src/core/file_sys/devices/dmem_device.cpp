// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "common/logging/log.h"
#include "core/file_sys/devices/dmem_device.h"
#include "core/kernel/kernel.h"
#include "core/kernel/process.h"
#include "core/libraries/kernel/kernel.h"
#include "core/libraries/kernel/memory.h"

namespace Core::Devices {

std::shared_ptr<BaseDevice> DmemDevice::Create(u32 handle, const char*, s32, u16) {
    return std::make_shared<DmemDevice>(handle);
}

KernelError DmemDevice::ioctl(u32 cmd, void* args) {
    LOG_DEBUG(Kernel_Vmm, "called, cmd = {:#x}", cmd);
    auto* memory = Core::Memory::Instance();
    auto& dmem = memory->GetDmemManager();

    switch (cmd) {
    case GetMemorySize: {
        *reinterpret_cast<u64*>(args) = memory->GetTotalDirectSize();
        break;
    }
    case GetMemoryType: {
        auto* data = reinterpret_cast<GetMemoryTypeArgs*>(args);
        return dmem.GetDirectMemoryType(data->addr, &data->mtype, &data->out_start, &data->out_end);
    }
    case AllocateMemory:
    case AllocateMiniAppMemory: {
        auto* data = reinterpret_cast<AllocateMemoryArgs*>(args);
        PAddr search_start = data->search_start;
        PAddr search_end = data->search_end;
        if (Core::PrimaryProc().process_type ==
                Libraries::Kernel::ORBIS_KERNEL_PROCESS_TYPE_SYSTEM &&
            Core::CurProc().process_type != Libraries::Kernel::ORBIS_KERNEL_PROCESS_TYPE_BIG_APP) {
            if (search_start < DmemManager::VSH_DMEM_BASE) {
                search_start = DmemManager::VSH_DMEM_BASE;
            }
            if (search_end <= DmemManager::VSH_DMEM_BASE) {
                search_end = DmemManager::VSH_DMEM_BASE + DmemManager::VSH_DMEM_SIZE;
            }
        }
        return dmem.Allocate(search_start, search_end, data->size, data->alignment,
                             data->memory_type, &data->search_start);
    }
    case AllocateMainMemory: {
        auto* data = reinterpret_cast<AllocateMemoryArgs*>(args);
        PAddr search_start = 0;
        PAddr search_end = memory->GetTotalDirectSize();
        if (Core::PrimaryProc().process_type ==
                Libraries::Kernel::ORBIS_KERNEL_PROCESS_TYPE_SYSTEM &&
            Core::CurProc().process_type != Libraries::Kernel::ORBIS_KERNEL_PROCESS_TYPE_BIG_APP) {
            search_start = DmemManager::VSH_DMEM_BASE;
            search_end = DmemManager::VSH_DMEM_BASE + DmemManager::VSH_DMEM_SIZE;
        }
        return dmem.Allocate(search_start, search_end, data->size, data->alignment,
                             data->memory_type, &data->search_start);
    }
    case ReleaseMemory: {
        auto* data = reinterpret_cast<ReleaseMemoryArgs*>(args);
        return dmem.Free(data->addr, data->size, false);
    }
    case CheckedReleaseMemory: {
        auto* data = reinterpret_cast<ReleaseMemoryArgs*>(args);
        return dmem.Free(data->addr, data->size, true);
    }
    case AvailableMemorySize: {
        auto* data = reinterpret_cast<AvailableMemoryArgs*>(args);
        PAddr search_start = data->search_start;
        PAddr search_end = data->search_end;
        if (Core::PrimaryProc().process_type ==
                Libraries::Kernel::ORBIS_KERNEL_PROCESS_TYPE_SYSTEM &&
            Core::CurProc().process_type != Libraries::Kernel::ORBIS_KERNEL_PROCESS_TYPE_BIG_APP) {
            if (search_start < DmemManager::VSH_DMEM_BASE) {
                search_start = DmemManager::VSH_DMEM_BASE;
            }
            if (search_end <= DmemManager::VSH_DMEM_BASE) {
                search_end = DmemManager::VSH_DMEM_BASE + DmemManager::VSH_DMEM_SIZE;
            }
        }
        return dmem.QueryAvailable(search_start, search_end, data->alignment, &data->search_start,
                                   &data->out_size);
    }
    case MemoryQuery: {
        auto* data = reinterpret_cast<MemoryQueryArgs*>(args);
        auto* info = reinterpret_cast<::Libraries::Kernel::OrbisQueryInfo*>(data->query_info);
        return dmem.Query(data->addr, data->flags & 1, &info->start, &info->end, &info->memoryType);
    }
    case ProtectMemory: {
        auto* data = reinterpret_cast<ProtectMemoryArgs*>(args);
        return dmem.Protect(data->start, data->size, data->pid, data->prot);
    }
    default:
        LOG_WARNING(Kernel_Fs, "Unhandled ioctl {:#x}", cmd);
    }

    return KernelError::Ok;
}

KernelError DmemDevice::mmap(u64 offset, u64 size, Core::MemoryProt prot,
                             Core::MemoryProt* max_prot, Core::MemoryMapFlags flags,
                             std::shared_ptr<VmObject>* out_object) {
    auto* memory = Core::Memory::Instance();
    auto& dmem = memory->GetDmemManager();

    if (-1 < s64(offset) && size <= (DmemManager::DMEM_MAX_ADDRESS - offset)) {
        if (dmem.IsDmemBackingValid(offset, size, Core::DmemMemoryType::Invalid, prot, flags,
                                    max_prot)) {
            if ((prot & *max_prot) != prot) {
                return KernelError::Acces;
            }
            *out_object = dmem.GetDmemObject();
            return KernelError::Ok;
        }
    }

    return KernelError::Acces;
}

} // namespace Core::Devices
