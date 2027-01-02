// SPDX-FileCopyrightText: Copyright 2025-2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <bit>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#ifdef _WIN32
#include <windows.h>
#else
#include <sys/mman.h>
#include <unistd.h>
#endif
#include <fmt/format.h>

#include "common/alignment.h"
#include "common/assert.h"
#include "common/elf_info.h"
#include "common/error.h"
#include "common/logging/log.h"
#include "common/singleton.h"
#include "core/file_sys/devices/blockpool_device.h"
#include "core/file_sys/devices/dmem_device.h"
#include "core/file_sys/fs.h"
#include "core/kernel/kernel.h"
#include "core/kernel/process.h"
#include "core/libraries/kernel/kernel.h"
#include "core/libraries/kernel/memory.h"
#include "core/libraries/kernel/orbis_error.h"
#include "core/libraries/kernel/posix_error.h"
#include "core/libraries/kernel/process.h"
#include "core/libraries/libs.h"

namespace Libraries::Kernel {

static s32 CurrentSdkVersion() {
    return Core::GetGuestCompiledSdkVersion();
}

static s32 g_dmem_fd = -1;
static u32 g_blockpool_fd = -1;
static std::shared_ptr<Core::Devices::BaseDevice> g_dmem_device;
static std::shared_ptr<Core::Devices::BaseDevice> g_blockpool_device;
static Core::MemoryManager* g_memory;

using Core::MemoryMapFlags;
using Core::MemoryProt;

constexpr auto VIRTUAL_MAP_FLAGS =
    MemoryMapFlags::Fixed | MemoryMapFlags::NoOverwrite | MemoryMapFlags::NoCoalesce;
constexpr auto DIRECT_MAP_FLAGS =
    VIRTUAL_MAP_FLAGS | MemoryMapFlags::Stack | MemoryMapFlags::Sanitizer;
constexpr auto POOL_RESERVE_FLAGS = MemoryMapFlags::Fixed | MemoryMapFlags::NoOverwrite;

constexpr s32 GAME_DMEM_POOL = 1;
constexpr s32 DMEM_POOL_COUNT = 3;
constexpr PAddr TRACE_DMEM_START = 0x3000000000;
constexpr PAddr TRACE_DMEM_END = 0x3020000000;

static bool HasOnlyFlags(s32 flags, MemoryMapFlags allowed) {
    return (static_cast<u32>(flags) & ~static_cast<u32>(allowed)) == 0;
}

static bool HasOnlyProt(s32 prot, MemoryProt allowed) {
    return (static_cast<u32>(prot) & ~static_cast<u32>(allowed)) == 0;
}

u64 PS4_SYSV_ABI sceKernelGetDirectMemorySize() {
    u64 memory_size;
    const auto ret = g_dmem_device->ioctl(Core::Devices::DmemDevice::GetMemorySize, &memory_size);
    return ret == Core::KernelError::Ok ? memory_size : 0;
}

s32 PS4_SYSV_ABI sceKernelEnableDmemAliasing() {
    LOG_DEBUG(Kernel_Vmm, "called");
    g_memory->GetDmemManager().SetAliasing(Core::DmemAliasingMode::AllowGpuReadAliases);
    return ORBIS_OK;
}

template <typename T>
static void RedirectVshDirectSearch(T& search_start, T& search_end) {
    if (Core::PrimaryProc().process_type == ORBIS_KERNEL_PROCESS_TYPE_SYSTEM &&
        Core::CurProc().process_type != ORBIS_KERNEL_PROCESS_TYPE_BIG_APP) {
        if (search_start < Core::DmemManager::VSH_DMEM_BASE) {
            search_start = static_cast<T>(Core::DmemManager::VSH_DMEM_BASE);
        }
        if (search_end <= Core::DmemManager::VSH_DMEM_BASE) {
            search_end =
                static_cast<T>(Core::DmemManager::VSH_DMEM_BASE + Core::DmemManager::VSH_DMEM_SIZE);
        }
    }
}

s32 PS4_SYSV_ABI sceKernelAllocateDirectMemory(PAddr search_start, PAddr search_end, u64 size,
                                               u64 alignment, s32 memory_type, PAddr* out_addr) {
    RedirectVshDirectSearch(search_start, search_end);
    auto allocate_args = Core::Devices::DmemDevice::AllocateMemoryArgs{
        .search_start = search_start,
        .search_end = search_end,
        .size = size,
        .alignment = alignment,
        .memory_type = memory_type,
    };
    const auto ret =
        g_dmem_device->ioctl(Core::Devices::DmemDevice::AllocateMemory, &allocate_args);
    if (ret == Core::KernelError::Ok) {
        *out_addr = allocate_args.search_start;
        LOG_INFO(Kernel_Vmm,
                 "search_start = {:#x}, search_end = {:#x}, size = {:#x}, "
                 "alignment = {:#x}, memory_type = {:#x}, out_addr = {:#x}",
                 search_start, search_end, size, alignment, memory_type,
                 allocate_args.search_start);
    }
    return ToOrbisError(ret);
}

s32 PS4_SYSV_ABI sceKernelAllocateMainDirectMemory(u64 size, u64 alignment, s32 memory_type,
                                                   PAddr* out_addr) {
    return sceKernelAllocateDirectMemory(0, sceKernelGetDirectMemorySize(), size, alignment,
                                         memory_type, out_addr);
}

s32 PS4_SYSV_ABI sceKernelCheckedReleaseDirectMemory(u64 start, u64 len) {
    LOG_INFO(Kernel_Vmm, "called start = {:#x}, len = {:#x}", start, len);
    auto release_args = Core::Devices::DmemDevice::ReleaseMemoryArgs{
        .addr = start,
        .size = len,
    };
    return ToOrbisError(
        g_dmem_device->ioctl(Core::Devices::DmemDevice::CheckedReleaseMemory, &release_args));
}

s32 PS4_SYSV_ABI sceKernelReleaseDirectMemory(u64 start, u64 len) {
    LOG_INFO(Kernel_Vmm, "called start = {:#x}, len = {:#x}", start, len);
    auto release_args = Core::Devices::DmemDevice::ReleaseMemoryArgs{
        .addr = start,
        .size = len,
    };
    return ToOrbisError(
        g_dmem_device->ioctl(Core::Devices::DmemDevice::ReleaseMemory, &release_args));
}

s32 PS4_SYSV_ABI sceKernelProtectDirectMemory(PAddr start, u64 size, s32 prot) {
    auto protect_args = Core::Devices::DmemDevice::ProtectMemoryArgs{
        .start = start,
        .size = size,
        .pid = 0,
        .prot = static_cast<u32>(prot),
    };
    return ToOrbisError(
        g_dmem_device->ioctl(Core::Devices::DmemDevice::ProtectMemory, &protect_args));
}

s32 PS4_SYSV_ABI sceKernelProtectDirectMemoryForPID(PAddr start, u64 size, s32 prot, s32 pid) {
    if (pid == 0) {
        return ORBIS_KERNEL_ERROR_EINVAL;
    }
    auto protect_args = Core::Devices::DmemDevice::ProtectMemoryArgs{
        .start = start,
        .size = size,
        .pid = pid,
        .prot = static_cast<u32>(prot),
    };
    return ToOrbisError(
        g_dmem_device->ioctl(Core::Devices::DmemDevice::ProtectMemory, &protect_args));
}

s32 PS4_SYSV_ABI sceKernelAvailableDirectMemorySize(u64 search_start, u64 search_end, u64 alignment,
                                                    PAddr* out_addr, u64* out_size) {
    RedirectVshDirectSearch(search_start, search_end);
    LOG_INFO(Kernel_Vmm, "called search_start = {:#x}, search_end = {:#x}, alignment = {:#x}",
             search_start, search_end, alignment);

    auto available_args = Core::Devices::DmemDevice::AvailableMemoryArgs{
        .search_start = search_start,
        .search_end = search_end,
        .alignment = alignment,
    };
    const auto ret =
        g_dmem_device->ioctl(Core::Devices::DmemDevice::AvailableMemorySize, &available_args);
    if (ret == Core::KernelError::Ok) {
        if (out_addr) {
            *out_addr = available_args.search_start;
        }
        if (out_size) {
            *out_size = available_args.out_size;
        }
    }
    return ToOrbisError(ret);
}

s32 PS4_SYSV_ABI sceKernelVirtualQuery(const void* addr, s32 flags, OrbisVirtualQueryInfo* info,
                                       u64 infoSize) {
    const s32 ret = ToOrbisError(g_memory->VirtualQuery(std::bit_cast<VAddr>(addr), flags, info));
    LOG_INFO(Kernel_Vmm, "called addr = {}, flags = {:#x}, ret = {:#x}", fmt::ptr(addr), flags,
             ret);
    return ret;
}

s32 PS4_SYSV_ABI sceKernelReserveVirtualRange(VAddr* addr, u64 len, s32 flags, u64 alignment) {
    LOG_INFO(Kernel_Vmm, "addr = {:#x}, len = {:#x}, flags = {:#x}, alignment = {:#x}", *addr, len,
             flags, alignment);
    if (!Common::Is16KBAligned(*addr)) {
        LOG_ERROR(Kernel_Vmm, "Address is invalid!");
        return ORBIS_KERNEL_ERROR_EINVAL;
    }

    if (len == 0 || !Common::Is16KBAligned(len) || !HasOnlyFlags(flags, VIRTUAL_MAP_FLAGS)) {
        LOG_ERROR(Kernel_Vmm, "Map size is either zero or not 16KB aligned!");
        return ORBIS_KERNEL_ERROR_EINVAL;
    }

    if (alignment != 0) {
        if (!std::has_single_bit(alignment) || !Common::Is16KBAligned(alignment) ||
            std::countr_zero(alignment) >= 31) {
            LOG_ERROR(Kernel_Vmm, "Alignment value is invalid!");
            return ORBIS_KERNEL_ERROR_EINVAL;
        }
    } else {
        alignment = 16_KB;
    }

    auto reserve_flags = static_cast<MemoryMapFlags>(flags);
    if (True(reserve_flags & MemoryMapFlags::Fixed) && *addr == 0) {
        if (Common::ElfInfo::FW_170 <= CurrentSdkVersion()) {
            return ORBIS_KERNEL_ERROR_EINVAL;
        }
        reserve_flags &= ~MemoryMapFlags::Fixed;
        LOG_WARNING(Kernel_Vmm, "Map fixed with addr = 0");
    }

    const auto map_flags = reserve_flags | Core::MapAlignment(std::countr_zero(alignment)) |
                           MemoryMapFlags::Void | MemoryMapFlags::Shared;
    const s32 result = ToOrbisError(
        g_memory->MapMemory(addr, len, MemoryProt::NoAccess, map_flags, -1, 0, "anon"));
    LOG_INFO(Kernel_Vmm, "out_addr = {:#x}, ret = {:#x}", *addr, result);
    return result;
}

s32 PS4_SYSV_ABI sceKernelMapDirectMemory2(VAddr* addr, u64 len, s32 type, s32 prot, s32 flags,
                                           s64 phys_addr, u64 alignment);

static s32 MapDirectMemoryImpl(s32 pool_id, VAddr* addr, u64 len, s32 prot, s32 flags,
                               s64 phys_addr, u64 alignment) {
    LOG_INFO(Kernel_Vmm,
             "pool_id = {}, in_addr = {:#x}, len = {:#x}, prot = {:#x}, flags = {:#x}, "
             "phys_addr = {:#x}, alignment = {:#x}",
             pool_id, *addr, len, prot, flags, phys_addr, alignment);

    if (static_cast<u32>(pool_id) >= DMEM_POOL_COUNT) {
        return ORBIS_KERNEL_ERROR_EINVAL;
    }

    auto map_flags = static_cast<MemoryMapFlags>(flags);
    const bool is_trace_memory = phys_addr >= TRACE_DMEM_START && phys_addr < TRACE_DMEM_END;
    if (pool_id == GAME_DMEM_POOL && !is_trace_memory && False(map_flags & MemoryMapFlags::Stack) &&
        Common::ElfInfo::FW_250 <= CurrentSdkVersion()) {
        return sceKernelMapDirectMemory2(addr, len, -1, prot, flags, phys_addr, alignment);
    }

    if (!HasOnlyFlags(flags, DIRECT_MAP_FLAGS) || (alignment & (alignment - 1)) != 0 ||
        !HasOnlyProt(prot, MemoryProt::All) ||
        !Common::Is16KBAligned(*addr | alignment | phys_addr | len)) {
        return ORBIS_KERNEL_ERROR_EINVAL;
    }

    map_flags &= ~MemoryMapFlags::Stack;
    if (True(map_flags & MemoryMapFlags::Fixed) && *addr == 0) {
        if (Common::ElfInfo::FW_170 <= CurrentSdkVersion()) {
            return ORBIS_KERNEL_ERROR_EINVAL;
        }
        map_flags &= ~MemoryMapFlags::Fixed;
        LOG_WARNING(Kernel_Vmm, "Map fixed with addr = 0");
    }

    const s32 alignment_bits = std::bit_width(std::max<u64>(alignment, 16_KB));
    if (alignment_bits >= 32) {
        return ORBIS_KERNEL_ERROR_EINVAL;
    }
    map_flags |= Core::MapAlignment(alignment_bits - 1) | MemoryMapFlags::Shared;

    const auto mem_prot = static_cast<MemoryProt>(prot);
    const s32 ret = ToOrbisError(
        g_memory->MapMemory(addr, len, mem_prot, map_flags, g_dmem_fd, phys_addr, "anon"));
    LOG_INFO(Kernel_Vmm, "out_addr = {:#x}, ret = {:#x}", *addr, ret);
    return ret;
}

static s32 NameDirectMapping(s32 result, VAddr addr, u64 len, const char* name) {
    if (result != ORBIS_OK) {
        return result;
    }
    return sceKernelSetVirtualRangeName(reinterpret_cast<void*>(addr), len, name);
}

s32 PS4_SYSV_ABI sceKernelMapNamedDirectMemory(VAddr* addr, u64 len, s32 prot, s32 flags,
                                               s64 phys_addr, u64 alignment, const char* name) {
    const s32 ret =
        MapDirectMemoryImpl(GAME_DMEM_POOL, addr, len, prot, flags, phys_addr, alignment);
    return NameDirectMapping(ret, *addr, len, name);
}

s32 PS4_SYSV_ABI sceKernelMapDirectMemory(VAddr* addr, u64 len, s32 prot, s32 flags, s64 phys_addr,
                                          u64 alignment) {
    return MapDirectMemoryImpl(GAME_DMEM_POOL, addr, len, prot, flags, phys_addr, alignment);
}

s32 PS4_SYSV_ABI sceKernelInternalMapDirectMemory(s32 pool_id, VAddr* addr, u64 len, s32 prot,
                                                  s32 flags, s64 phys_addr, u64 alignment) {
    return MapDirectMemoryImpl(pool_id, addr, len, prot, flags, phys_addr, alignment);
}

s32 PS4_SYSV_ABI sceKernelInternalMapNamedDirectMemory(s32 pool_id, VAddr* addr, u64 len, s32 prot,
                                                       s32 flags, s64 phys_addr, u64 alignment,
                                                       const char* name) {
    const s32 ret = MapDirectMemoryImpl(pool_id, addr, len, prot, flags, phys_addr, alignment);
    return NameDirectMapping(ret, *addr, len, name);
}

s32 PS4_SYSV_ABI sceKernelMapDirectMemory2(VAddr* addr, u64 len, s32 type, s32 prot, s32 flags,
                                           s64 phys_addr, u64 alignment) {
    return ToOrbisError(
        g_memory->MapDirectMemory(addr, len, type, prot, flags, phys_addr, alignment));
}

s32 PS4_SYSV_ABI sceKernelMapNamedSystemFlexibleMemory(VAddr* addr, u64 len, s32 prot, s32 flags,
                                                       const char* name) {
    LOG_INFO(Kernel_Vmm, "in_addr = {:#x}, len = {:#x}, prot = {:#x}, flags = {:#x}, name ='{}'",
             *addr, len, prot, flags, name);

    if (len == 0 || !Common::Is16KBAligned(len) || !HasOnlyFlags(flags, VIRTUAL_MAP_FLAGS) ||
        !HasOnlyProt(prot, MemoryProt::All)) {
        LOG_ERROR(Kernel_Vmm, "len is 0 or not 16kb multiple");
        return ORBIS_KERNEL_ERROR_EINVAL;
    }

    auto map_flags = static_cast<MemoryMapFlags>(flags);
    if (True(map_flags & MemoryMapFlags::Fixed) && *addr == 0) {
        if (Common::ElfInfo::FW_170 <= CurrentSdkVersion()) {
            return ORBIS_KERNEL_ERROR_EINVAL;
        }
        map_flags &= ~MemoryMapFlags::Fixed;
        LOG_WARNING(Kernel_Vmm, "Map fixed with addr = 0");
    }

    if (name == nullptr) {
        LOG_ERROR(Kernel_Vmm, "name is invalid!");
        return ORBIS_KERNEL_ERROR_EFAULT;
    }

    if (std::strlen(name) >= ORBIS_KERNEL_MAXIMUM_NAME_LENGTH) {
        LOG_ERROR(Kernel_Vmm, "name exceeds 32 bytes!");
        return ORBIS_KERNEL_ERROR_ENAMETOOLONG;
    }

    if (*addr == 0) {
        *addr = 0x880000000ULL;
    }

    const auto mem_prot = static_cast<MemoryProt>(prot);
    map_flags |= MemoryMapFlags::Anon | MemoryMapFlags::System;
    const s32 ret = ToOrbisError(g_memory->MapMemory(addr, len, mem_prot, map_flags, -1, 0, name));
    LOG_INFO(Kernel_Vmm, "out_addr = {:#x}, ret = {:#x}", *addr, ret);
    return ret;
}

s32 PS4_SYSV_ABI sceKernelMapNamedFlexibleMemory(VAddr* addr, u64 len, s32 prot, s32 flags,
                                                 const char* name) {
    LOG_INFO(Kernel_Vmm, "in_addr = {:#x}, len = {:#x}, prot = {:#x}, flags = {:#x}, name ='{}'",
             *addr, len, prot, flags, name);

    if (len == 0 || !Common::Is16KBAligned(len) || !HasOnlyFlags(flags, VIRTUAL_MAP_FLAGS) ||
        !HasOnlyProt(prot, MemoryProt::All)) {
        LOG_ERROR(Kernel_Vmm, "len is 0 or not 16kb multiple");
        return ORBIS_KERNEL_ERROR_EINVAL;
    }

    if (name == nullptr) {
        LOG_ERROR(Kernel_Vmm, "name is invalid!");
        return ORBIS_KERNEL_ERROR_EFAULT;
    }

    if (std::strlen(name) >= ORBIS_KERNEL_MAXIMUM_NAME_LENGTH) {
        LOG_ERROR(Kernel_Vmm, "name exceeds 32 bytes!");
        return ORBIS_KERNEL_ERROR_ENAMETOOLONG;
    }

    auto flexible_flags = static_cast<MemoryMapFlags>(flags);
    if (True(flexible_flags & MemoryMapFlags::Fixed) && *addr == 0) {
        if (Common::ElfInfo::FW_170 <= CurrentSdkVersion()) {
            return ORBIS_KERNEL_ERROR_EINVAL;
        }
        flexible_flags &= ~MemoryMapFlags::Fixed;
        LOG_WARNING(Kernel_Vmm, "Map fixed with addr = 0");
    }

    const auto mem_prot = static_cast<MemoryProt>(prot);
    const auto map_flags = flexible_flags | MemoryMapFlags::Anon;
    const s32 ret = ToOrbisError(g_memory->MapMemory(addr, len, mem_prot, map_flags, -1, 0, name));
    LOG_INFO(Kernel_Vmm, "out_addr = {:#x}, ret = {:#x}", *addr, ret);
    return ret;
}

s32 PS4_SYSV_ABI sceKernelMapFlexibleMemory(VAddr* addr, u64 len, s32 prot, s32 flags) {
    return sceKernelMapNamedFlexibleMemory(addr, len, prot, flags, "anon");
}

s32 PS4_SYSV_ABI sceKernelQueryMemoryProtection(void* addr, VAddr* start, VAddr* end, u32* prot) {
    LOG_INFO(Kernel_Vmm, "called, addr = {:#x}", VAddr(addr));
    return ToOrbisError(g_memory->QueryProtection(std::bit_cast<VAddr>(addr), start, end, prot));
}

s32 PS4_SYSV_ABI sceKernelMprotect(VAddr addr, u64 size, s32 prot) {
    LOG_INFO(Kernel_Vmm, "called addr = {:#x}, size = {:#x}, prot = {:#x}", addr, size, prot);
    const auto mem_prot = static_cast<MemoryProt>(prot);
    return ToOrbisError(g_memory->Protect(addr, size, mem_prot));
}

s32 PS4_SYSV_ABI posix_mprotect(VAddr addr, u64 size, s32 prot) {
    s32 result = sceKernelMprotect(addr, size, prot);
    if (result < 0) {
        ErrSceToPosix(result);
        return -1;
    }
    return result;
}

s32 PS4_SYSV_ABI sceKernelMtypeprotect(VAddr addr, u64 size, s32 mtype, s32 prot) {
    LOG_INFO(Kernel_Vmm, "called addr = {:#x}, size = {:#x}, prot = {:#x}", addr, size, prot);
    const auto mem_prot = static_cast<MemoryProt>(prot);
    const auto mem_type = static_cast<Core::DmemMemoryType>(mtype);
    return ToOrbisError(g_memory->ProtectType(addr, size, mem_type, mem_prot));
}

s32 PS4_SYSV_ABI sceKernelDirectMemoryQuery(PAddr addr, s32 flags, OrbisQueryInfo* query_info,
                                            u64 info_size) {
    LOG_INFO(Kernel_Vmm, "called addr = {:#x}, flags = {:#x}", addr, flags);
    auto query_args = Core::Devices::DmemDevice::MemoryQueryArgs{
        .pool_id = 0,
        .flags = flags,
        .addr = addr,
        .query_info = query_info,
        .info_size = info_size,
    };
    return ToOrbisError(g_dmem_device->ioctl(Core::Devices::DmemDevice::MemoryQuery, &query_args));
}

s32 PS4_SYSV_ABI sceKernelAvailableFlexibleMemorySize(u64* out_size) {
    *out_size = g_memory->GetAvailableFlexibleSize();
    LOG_INFO(Kernel_Vmm, "called size = {:#x}", *out_size);
    return ORBIS_OK;
}

void PS4_SYSV_ABI _sceKernelRtldSetApplicationHeapAPI(void* func[]) {
    auto& dl = Core::CurProc().p_dynlib;
    dl.SetHeapApi(func);
}

s32 PS4_SYSV_ABI sceKernelGetDirectMemoryType(u64 addr, s32* out_memory_type, VAddr* out_start,
                                              VAddr* out_end) {
    LOG_WARNING(Kernel_Vmm, "called, direct memory addr = {:#x}", addr);
    auto type_args = Core::Devices::DmemDevice::GetMemoryTypeArgs{
        .addr = addr,
    };
    const auto ret = g_dmem_device->ioctl(Core::Devices::DmemDevice::GetMemoryType, &type_args);
    if (ret == Core::KernelError::Ok) {
        *out_memory_type = type_args.mtype;
        *out_start = type_args.out_start;
        *out_end = type_args.out_end;
    }
    return ToOrbisError(ret);
}

s32 PS4_SYSV_ABI sceKernelIsStack(VAddr addr, VAddr* out_start, VAddr* out_end) {
    LOG_DEBUG(Kernel_Vmm, "called, addr = {:#x}", addr);

    VAddr start, end;
    Core::VmEntryFlags eflags;
    if (const auto ret = g_memory->QueryProtection(addr, &start, &end, nullptr, &eflags);
        ret != Core::KernelError::Ok) {
        return ToOrbisError(ret);
    }

    if (False(eflags & (Core::VmEntryFlags::GrowsDown | Core::VmEntryFlags::GrowsUp))) {
        if (out_start) {
            *out_start = 0;
        }
        if (out_end) {
            *out_end = 0;
        }
    } else {
        if (out_start) {
            *out_start = start;
        }
        if (out_end) {
            *out_end = end;
        }
    }

    return ORBIS_OK;
}

u32 PS4_SYSV_ABI sceKernelIsAddressSanitizerEnabled() {
    LOG_DEBUG(Kernel, "called");
    return false;
}

s32 PS4_SYSV_ABI sceKernelBatchMap(OrbisKernelBatchMapEntry* entries, s32 numEntries,
                                   s32* numEntriesOut) {
    return sceKernelBatchMap2(entries, numEntries, numEntriesOut,
                              static_cast<s32>(MemoryMapFlags::Fixed));
}

s32 PS4_SYSV_ABI sceKernelBatchMap2(OrbisKernelBatchMapEntry* entries, s32 numEntries,
                                    s32* numEntriesOut, s32 flags) {
    s32 result = ORBIS_OK;
    s32 processed = 0;
    for (s32 i = 0; i < numEntries; i++, processed++) {
        if (entries == nullptr || entries[i].length == 0 || entries[i].operation > 4) {
            result = ORBIS_KERNEL_ERROR_EINVAL;
            break; // break and assign a value to numEntriesOut.
        }

        switch (entries[i].operation) {
        case MemoryOpTypes::ORBIS_KERNEL_MAP_OP_MAP_DIRECT: {
            result = sceKernelMapNamedDirectMemory(&entries[i].start, entries[i].length,
                                                   entries[i].protection, flags,
                                                   static_cast<s64>(entries[i].offset), 0, "anon");
            break;
        }
        case MemoryOpTypes::ORBIS_KERNEL_MAP_OP_UNMAP: {
            result = sceKernelMunmap(entries[i].start, entries[i].length);
            break;
        }
        case MemoryOpTypes::ORBIS_KERNEL_MAP_OP_PROTECT: {
            result = sceKernelMprotect(entries[i].start, entries[i].length, entries[i].protection);
            break;
        }
        case MemoryOpTypes::ORBIS_KERNEL_MAP_OP_MAP_FLEXIBLE: {
            result = sceKernelMapNamedFlexibleMemory(&entries[i].start, entries[i].length,
                                                     entries[i].protection, flags, "anon");
            break;
        }
        case MemoryOpTypes::ORBIS_KERNEL_MAP_OP_TYPE_PROTECT: {
            result = sceKernelMtypeprotect(entries[i].start, entries[i].length, entries[i].type,
                                           entries[i].protection);
            break;
        }
        default: {
            UNREACHABLE();
        }
        }

        if (result != ORBIS_OK) {
            LOG_ERROR(Kernel_Vmm, "failed with error code {:#x}", result);
            break;
        }
    }
    if (numEntriesOut != NULL) { // can be zero. do not return an error code.
        *numEntriesOut = processed;
    }
    return result;
}

s32 PS4_SYSV_ABI sceKernelSetVirtualRangeName(const void* addr, u64 len, const char* name) {
    if (name == nullptr) {
        LOG_ERROR(Kernel_Vmm, "name is invalid!");
        return ORBIS_KERNEL_ERROR_EFAULT;
    }

    if (std::strlen(name) >= ORBIS_KERNEL_MAXIMUM_NAME_LENGTH) {
        LOG_ERROR(Kernel_Vmm, "name exceeds 32 bytes!");
        return ORBIS_KERNEL_ERROR_ENAMETOOLONG;
    }

    g_memory->NameVirtualRange(std::bit_cast<VAddr>(addr), len, name);
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceKernelClearVirtualRangeName(const void* addr, u64 len) {
    g_memory->NameVirtualRange(std::bit_cast<VAddr>(addr), len, "");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceKernelMemoryPoolExpand(u64 search_start, u64 search_end, u64 size,
                                           u64 alignment, u64* phys_addr_out) {
    if (alignment - 1 & alignment) {
        return ORBIS_KERNEL_ERROR_EINVAL;
    }

    auto expand_args = Core::Devices::BlockpoolDevice::PoolExpandArgs{
        .size = size,
        .start = search_start,
        .end = search_end,
        .flags =
            alignment ? static_cast<u32>(Core::MapAlignment(std::bit_width(alignment) - 1)) : 0,
    };
    const auto ret =
        g_blockpool_device->ioctl(Core::Devices::BlockpoolDevice::PoolExpand, &expand_args);
    if (ret == Core::KernelError::Ok) {
        *phys_addr_out = expand_args.start;
        LOG_INFO(Kernel_Vmm,
                 "search_start = {:#x}, search_end = {:#x}, len = {:#x}, alignment = {:#x}, "
                 "out_addr = {:#x}",
                 search_start, search_end, size, alignment, expand_args.start);
    }
    return ToOrbisError(ret);
}

s32 PS4_SYSV_ABI sceKernelMemoryPoolReserve(VAddr addr_in, u64 size, u64 alignment, s32 flags,
                                            VAddr* addr_out) {
    LOG_INFO(Kernel_Vmm, "addr_in = {:#x}, size = {:#x}, alignment = {:#x}, flags = {:#x}", addr_in,
             size, alignment, flags);

    if (!HasOnlyFlags(flags, POOL_RESERVE_FLAGS)) {
        return ORBIS_KERNEL_ERROR_EINVAL;
    }

    auto map_flags = static_cast<MemoryMapFlags>(flags) | MemoryMapFlags::Shared;
    if (alignment != 0) {
        if (!std::has_single_bit(alignment)) {
            return ORBIS_KERNEL_ERROR_EINVAL;
        }
        map_flags |= Core::MapAlignment(std::bit_width(alignment) - 1);
    }

    const s32 ret = ToOrbisError(
        g_memory->MapMemory(&addr_in, size, MemoryProt::CpuReadWrite | MemoryProt::GpuReadWrite,
                            map_flags, g_blockpool_fd, 0, "anon"));
    if (ret == ORBIS_OK) {
        *addr_out = addr_in;
    }
    LOG_INFO(Kernel_Vmm, "out_addr = {:#x}, ret = {:#x}", *addr_out, ret);
    return ret;
}

s32 PS4_SYSV_ABI sceKernelMemoryPoolCommit(VAddr addr, u64 len, s32 type, s32 prot, s32 flags) {
    LOG_INFO(Kernel_Vmm, "addr = {:#x}, len = {:#x}, type = {:#x}, prot = {:#x}, flags = {:#x}",
             addr, len, type, prot, flags);
    const auto mem_prot = static_cast<MemoryProt>(prot);
    return ToOrbisError(g_memory->PoolMap(addr, len, mem_prot, type));
}

s32 PS4_SYSV_ABI sceKernelMemoryPoolDecommit(VAddr addr, u64 len, s32 flags) {
    LOG_INFO(Kernel_Vmm, "addr = {:#x}, len = {:#x}, flags = {:#x}", addr, len, flags);
    return ToOrbisError(g_memory->PoolUnmap(addr, len));
}

s32 PS4_SYSV_ABI sceKernelMemoryPoolBatch(const OrbisKernelMemoryPoolBatchEntry* entries, s32 count,
                                          s32* num_processed, s32 flags) {
    if (entries == nullptr) {
        return ORBIS_KERNEL_ERROR_EINVAL;
    }
    s32 result = ORBIS_OK;
    s32 processed = 0;

    for (s32 i = 0; i < count; i++, processed++) {
        OrbisKernelMemoryPoolBatchEntry entry = entries[i];
        switch (entry.opcode) {
        case OrbisKernelMemoryPoolOpcode::Commit: {
            result = sceKernelMemoryPoolCommit(entry.commit_params.addr, entry.commit_params.len,
                                               entry.commit_params.type, entry.commit_params.prot,
                                               entry.flags);
            break;
        }
        case OrbisKernelMemoryPoolOpcode::Decommit: {
            result = sceKernelMemoryPoolDecommit(entry.decommit_params.addr,
                                                 entry.decommit_params.len, entry.flags);
            break;
        }
        case OrbisKernelMemoryPoolOpcode::Protect: {
            result = sceKernelMprotect(entry.protect_params.addr, entry.protect_params.len,
                                       entry.protect_params.prot);
            break;
        }
        case OrbisKernelMemoryPoolOpcode::TypeProtect: {
            result = sceKernelMtypeprotect(
                entry.type_protect_params.addr, entry.type_protect_params.len,
                entry.type_protect_params.type, entry.type_protect_params.prot);
            break;
        }
        case OrbisKernelMemoryPoolOpcode::Move: {
            result =
                sceKernelMemoryPoolMove(entry.move_params.dest_addr, entry.move_params.src_addr,
                                        entry.move_params.len, entry.flags);
            break;
        }
        default: {
            result = ORBIS_KERNEL_ERROR_EINVAL;
            break;
        }
        }

        if (result != ORBIS_OK) {
            break;
        }
    }

    if (num_processed != nullptr) {
        *num_processed = processed;
    }
    return result;
}

s32 PS4_SYSV_ABI sceKernelMemoryPoolMove(VAddr dest_addr, VAddr src_addr, u64 len, u64 flags) {
    if (flags != 0) {
        return ORBIS_KERNEL_ERROR_EINVAL;
    }
    return ToOrbisError(g_memory->PoolMove(dest_addr, src_addr, len));
}

s32 PS4_SYSV_ABI blockpool_open(s32 flags) {
    if (flags != 0) {
        *__Error() = POSIX_EINVAL;
        return -1;
    }
    auto* h = Common::Singleton<Core::FileSys::HandleTable>::Instance();
    const s32 fd = h->CreateHandle();
    auto* file = h->GetFile(fd);
    file->is_opened = true;
    file->type = Core::FileSys::FileType::Blockpool;
    file->device = Core::Devices::BlockpoolDevice::Create(fd, nullptr, 0, 0);
    return fd;
}

s32 PS4_SYSV_ABI blockpool_map(VAddr addr, u64 len, s32 type, s32 prot, u32 flags) {
    const s32 err = sceKernelMemoryPoolCommit(addr, len, type, prot, flags);
    if (err != ORBIS_OK) {
        ErrSceToPosix(err);
        return -1;
    }
    return 0;
}

s32 PS4_SYSV_ABI blockpool_unmap(VAddr addr, u64 len, u32 flags) {
    const s32 err = sceKernelMemoryPoolDecommit(addr, len, flags);
    if (err != ORBIS_OK) {
        ErrSceToPosix(err);
        return -1;
    }
    return 0;
}

s32 PS4_SYSV_ABI blockpool_batch(const OrbisKernelMemoryPoolBatchEntry* entries, s32 count,
                                 s32* num_processed, u32 flags) {
    const s32 err =
        sceKernelMemoryPoolBatch(entries, count, num_processed, static_cast<s32>(flags));
    if (err != ORBIS_OK) {
        ErrSceToPosix(err);
        return -1;
    }
    return 0;
}

namespace {

constexpr u32 ORBIS_JITSHM_GET_INFO = 0x40188009;

struct JitShmInfo {
    u64 vaddr;
    u64 size;
    u32 flags;
    u32 reserved;
};
static_assert(sizeof(JitShmInfo) == 0x18);

class JitShmDevice final : public Core::Devices::BaseDevice {
public:
    JitShmDevice(std::shared_ptr<Core::VmObject> object, VAddr vaddr, u64 size, s32 flags)
        : m_object{std::move(object)}, m_vaddr{vaddr}, m_size{size}, m_flags{flags} {}

    ~JitShmDevice() override {
        if (m_object && m_object.use_count() == 1 && !m_object->anon.backing.empty()) {
            Core::Memory::Instance()->GetFlexiblePool().Free(m_object->anon.backing);
            m_object->anon.backing.clear();
        }
    }

    Core::KernelError ioctl(u32 cmd, void* args) override {
        if (cmd != ORBIS_JITSHM_GET_INFO) {
            return Core::KernelError::NotTy;
        }
        if (args == nullptr) {
            return Core::KernelError::Fault;
        }
        const JitShmInfo info{m_vaddr, m_size, static_cast<u32>(m_flags), 0};
        std::memcpy(args, &info, sizeof(info));
        return Core::KernelError::Ok;
    }

    Core::KernelError mmap(u64 offset, u64 size, Core::MemoryProt prot, Core::MemoryProt* max_prot,
                           Core::MemoryMapFlags flags,
                           std::shared_ptr<Core::VmObject>* out_object) override {
        if (offset + size > m_size) {
            return Core::KernelError::Inval;
        }
        if (max_prot != nullptr) {
            *max_prot = Core::MemoryProt::All;
        }
        *out_object = m_object;
        return Core::KernelError::Ok;
    }

    std::shared_ptr<Core::VmObject> Object() const {
        return m_object;
    }

    u64 Size() const {
        return m_size;
    }

private:
    std::shared_ptr<Core::VmObject> m_object;
    VAddr m_vaddr{};
    u64 m_size{};
    s32 m_flags{};
};

} // namespace

s32 PS4_SYSV_ABI sys_jitshm_create(const char* name, u64 size, s32 flags) {
    if (size == 0) {
        *__Error() = POSIX_EINVAL;
        return -1;
    }
    const u64 aligned_size = Common::AlignUpPow2(size, Core::DmemManager::PAGE_SIZE);
    auto object = std::make_shared<Core::VmObject>();
    object->type = Core::VmObjectType::JitShm;
    object->budget_ptype = Core::BudgetPtype::BigApp;
    object->size = aligned_size;

    auto* memory = Core::Memory::Instance();
    if (!memory->GetFlexiblePool().Allocate(aligned_size, object->anon.backing)) {
        *__Error() = POSIX_ENOMEM;
        return -1;
    }

    VAddr reserved_va = 0;
    const std::string label = name != nullptr ? name : "jitshm";
    if (const auto err = memory->MapMemory(&reserved_va, aligned_size, Core::MemoryProt::NoAccess,
                                           Core::MemoryMapFlags::Void, -1, 0, label);
        err != Core::KernelError::Ok) {
        memory->GetFlexiblePool().Free(object->anon.backing);
        object->anon.backing.clear();
        *__Error() = ToErrno(err);
        return -1;
    }

    auto* h = Common::Singleton<Core::FileSys::HandleTable>::Instance();
    const s32 fd = h->CreateHandle();
    auto* file = h->GetFile(fd);
    file->is_opened = true;
    file->type = Core::FileSys::FileType::Device;
    file->m_guest_name = label;
    file->device = std::make_shared<JitShmDevice>(object, reserved_va, aligned_size, flags);

    VAddr zero_va = 0;
    if (memory->MapMemory(&zero_va, aligned_size, Core::MemoryProt::CpuReadWrite,
                          Core::MemoryMapFlags::Shared, fd, 0,
                          "jitshm-init") == Core::KernelError::Ok) {
        std::memset(reinterpret_cast<void*>(zero_va), 0, aligned_size);
        memory->UnmapMemory(zero_va, aligned_size);
    }
    return fd;
}

s32 PS4_SYSV_ABI sys_jitshm_alias(s32 fd, s32 flags) {
    auto* h = Common::Singleton<Core::FileSys::HandleTable>::Instance();
    auto* file = h->GetFile(fd);
    if (file == nullptr || file->type != Core::FileSys::FileType::Device) {
        *__Error() = POSIX_EBADF;
        return -1;
    }
    auto src = std::dynamic_pointer_cast<JitShmDevice>(file->device);
    if (!src) {
        *__Error() = POSIX_EINVAL;
        return -1;
    }

    auto* memory = Core::Memory::Instance();
    VAddr alias_va = 0;
    if (const auto err = memory->MapMemory(&alias_va, src->Size(), Core::MemoryProt::NoAccess,
                                           Core::MemoryMapFlags::Void, -1, 0, "jitshm");
        err != Core::KernelError::Ok) {
        *__Error() = ToErrno(err);
        return -1;
    }

    const s32 alias_fd = h->CreateHandle();
    auto* alias_file = h->GetFile(alias_fd);
    alias_file->is_opened = true;
    alias_file->type = Core::FileSys::FileType::Device;
    alias_file->m_guest_name = file->m_guest_name;
    alias_file->device =
        std::make_shared<JitShmDevice>(src->Object(), alias_va, src->Size(), flags);
    return alias_fd;
}

s32 PS4_SYSV_ABI sceKernelMemoryPoolGetBlockStats(OrbisKernelMemoryPoolBlockStats* out_stats,
                                                  u64 size) {
    OrbisKernelMemoryPoolBlockStats stats;
    const auto ret =
        g_blockpool_device->ioctl(Core::Devices::BlockpoolDevice::GetBlockStats, &stats);
    if (ret == Core::KernelError::Ok) {
        std::memcpy(out_stats, &stats,
                    std::min<u64>(size, sizeof(OrbisKernelMemoryPoolBlockStats)));
    }
    return ToOrbisError(ret);
}

VAddr PS4_SYSV_ABI posix_mmap(VAddr addr, u64 len, s32 prot, s32 flags, s32 fd, s64 phys_addr) {
    LOG_INFO(
        Kernel_Vmm,
        "called addr = {:#x}, len = {:#x}, prot = {:#x}, flags = {:#x}, fd = {}, phys_addr = {:#x}",
        addr, len, prot, flags, fd, phys_addr);

    if (len == 0) {
        // If length is 0, mmap returns EINVAL.
        ErrSceToPosix(ORBIS_KERNEL_ERROR_EINVAL);
        return -1;
    }

    const auto mem_prot = static_cast<MemoryProt>(prot);
    const auto mem_flags = static_cast<MemoryMapFlags>(flags);
    const auto result = g_memory->MapMemory(&addr, len, mem_prot, mem_flags, fd, phys_addr, "anon");
    LOG_INFO(Kernel_Vmm, "out_addr = {:#x}, ret = {}", addr, result);

    if (result != Core::KernelError::Ok) {
        // If the memory mappings fail, mmap sets errno to the appropriate error code,
        // then returns (void*)-1;
        *__Error() = Core::ToErrno(result);
        return -1;
    }

    return addr;
}

s32 PS4_SYSV_ABI sceKernelMmap(VAddr addr, u64 len, s32 prot, s32 flags, s32 fd, s64 phys_addr,
                               VAddr* res) {
    VAddr addr_out = posix_mmap(addr, len, prot, flags, fd, phys_addr);

    if (addr_out == -1) {
        // posix_mmap failed, calculate and return the appropriate kernel error code using errno.
        LOG_ERROR(Kernel_Fs, "error = {}", *__Error());
        return ErrnoToSceKernelError(*__Error());
    }

    // Set the outputted address
    *res = addr_out;
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceKernelConfiguredFlexibleMemorySize(u64* out_size) {
    if (out_size == nullptr) {
        return ORBIS_KERNEL_ERROR_EINVAL;
    }

    *out_size = g_memory->GetTotalFlexibleSize();
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceKernelMunmap(VAddr addr, u64 len) {
    LOG_INFO(Kernel_Vmm, "addr = {:#x}, len = {:#x}", addr, len);
    if (len == 0) {
        return ORBIS_KERNEL_ERROR_EINVAL;
    }
    return ToOrbisError(g_memory->UnmapMemory(addr, len));
}

s32 PS4_SYSV_ABI posix_munmap(VAddr addr, u64 len) {
    s32 result = sceKernelMunmap(addr, len);
    if (result < 0) {
        LOG_ERROR(Kernel_Pthread, "error = {}", result);
        ErrSceToPosix(result);
        return -1;
    }
    return result;
}

s32 PS4_SYSV_ABI posix_mlock(const void* addr, u64 len) {
    if (!addr || len == 0) {
        *__Error() = POSIX_EINVAL;
        return -1;
    }

    const VAddr raw_addr = reinterpret_cast<VAddr>(addr);
    if (raw_addr + len < raw_addr) {
        *__Error() = POSIX_EINVAL;
        return -1;
    }

    LOG_DEBUG(Kernel_Vmm, "(STUBBED) addr = {}, len = {:#x}", fmt::ptr(addr), len);
    return 0;
}

s32 PS4_SYSV_ABI sceKernelMlock(void* addr, u64 len) {
    s32 result = posix_mlock(addr, len);
    if (result < 0) {
        LOG_ERROR(Kernel_Vmm, "addr = {}, len = {:#x}, error = {:#x}", fmt::ptr(addr), len,
                  *__Error());
        return ErrnoToSceKernelError(*__Error());
    }
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI posix_munlock(const void* addr, u64 len) {
    if (!addr || len == 0) {
        *__Error() = POSIX_EINVAL;
        return -1;
    }

    const VAddr raw_addr = reinterpret_cast<VAddr>(addr);
    if (raw_addr + len < raw_addr) {
        *__Error() = POSIX_EINVAL;
        return -1;
    }

    LOG_DEBUG(Kernel_Vmm, "(STUBBED) addr = {}, len = {:#x}", fmt::ptr(addr), len);
    return 0;
}

s32 PS4_SYSV_ABI sceKernelMunlock(void* addr, u64 len) {
    s32 result = posix_munlock(addr, len);
    if (result < 0) {
        LOG_ERROR(Kernel_Vmm, "addr = {}, len = {:#x}, error = {:#x}", fmt::ptr(addr), len,
                  *__Error());
        return ErrnoToSceKernelError(*__Error());
    }
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceKernelReleaseFlexibleMemory(void* addr, u64 len) {
    const VAddr raw_addr = reinterpret_cast<VAddr>(addr);

    if (!addr || len == 0 || !Common::Is16KBAligned(raw_addr | len)) {
        return ORBIS_KERNEL_ERROR_EINVAL;
    }

    LOG_DEBUG(Kernel_Vmm, "addr = {}, len = {:#x}", fmt::ptr(addr), len);

#if defined(_WIN32)
    if (!VirtualAlloc(addr, len, MEM_RESET, PAGE_READWRITE)) {
        LOG_ERROR(Kernel_Vmm, "VirtualAlloc failed: {}", Common::GetLastErrorMsg());
        return ORBIS_KERNEL_ERROR_EINVAL;
    }
#elif defined(__APPLE__)
    if (madvise(addr, len, MADV_FREE) != 0) {
        LOG_ERROR(Kernel_Vmm, "madvise failed: {}", Common::GetLastErrorMsg());
        return ORBIS_KERNEL_ERROR_EINVAL;
    }
#else
    if (madvise(addr, len, MADV_DONTNEED) != 0) {
        LOG_ERROR(Kernel_Vmm, "madvise failed: {}", Common::GetLastErrorMsg());
        return ORBIS_KERNEL_ERROR_EINVAL;
    }
#endif

    return ORBIS_OK;
}

s32 PS4_SYSV_ABI posix_madvise(void* addr, u64 len, s32 behav) {
    if (addr == nullptr || behav < 0 || behav > 10) {
        *__Error() = POSIX_EINVAL;
        return -1;
    }
    if (len == 0) {
        return 0;
    }
    const VAddr raw_addr = reinterpret_cast<VAddr>(addr);
    if (raw_addr + len < raw_addr) {
        *__Error() = POSIX_EINVAL;
        return -1;
    }

#if defined(__APPLE__) || defined(__linux__)
    const u64 page_size = static_cast<u64>(std::max<long>(sysconf(_SC_PAGESIZE), 4096));
    if (behav == 5) {
#ifdef MADV_FREE
        const VAddr start = Common::AlignUp(raw_addr, page_size);
        const VAddr end = Common::AlignDown(raw_addr + len, page_size);
        if (end > start) {
            madvise(reinterpret_cast<void*>(start), end - start, MADV_FREE);
        }
#endif
        return 0;
    }

    int host_behav = -1;
    switch (behav) {
    case 0:
        host_behav = MADV_NORMAL;
        break;
    case 1:
        host_behav = MADV_RANDOM;
        break;
    case 2:
        host_behav = MADV_SEQUENTIAL;
        break;
    case 3:
        host_behav = MADV_WILLNEED;
        break;
    case 4:
#if defined(__APPLE__)
        host_behav = MADV_DONTNEED;
#elif defined(MADV_COLD)
        host_behav = MADV_COLD;
#endif
        break;
    default:
        break;
    }
    if (host_behav == -1) {
        return 0;
    }

    const VAddr start = Common::AlignDown(raw_addr, page_size);
    const VAddr end = Common::AlignUp(raw_addr + len, page_size);
    if (end < start) {
        *__Error() = POSIX_EINVAL;
        return -1;
    }
    if (madvise(reinterpret_cast<void*>(start), end - start, host_behav) != 0) {
        *__Error() = errno == ENOMEM ? POSIX_ENOMEM : POSIX_EINVAL;
        return -1;
    }
#elif defined(_WIN32)
    if (behav == 5) {
        const VAddr start = Common::AlignUp(raw_addr, 4096ULL);
        const VAddr end = Common::AlignDown(raw_addr + len, 4096ULL);
        if (end > start) {
            VirtualAlloc(reinterpret_cast<void*>(start), end - start, MEM_RESET, PAGE_READWRITE);
        }
    }
#endif
    return 0;
}

s32 PS4_SYSV_ABI posix_mincore(const void* addr, u64 len, u8* vec) {
    if (len == 0) {
        return 0;
    }
    const VAddr raw_addr = reinterpret_cast<VAddr>(addr);
    if (addr == nullptr || raw_addr + len < raw_addr) {
        *__Error() = POSIX_ENOMEM;
        return -1;
    }
    if (vec == nullptr) {
        *__Error() = POSIX_EFAULT;
        return -1;
    }
    const auto err = g_memory->Mincore(raw_addr, len, vec);
    if (err != Core::KernelError::Ok) {
        *__Error() = Core::ToErrno(err);
        return -1;
    }
    return 0;
}

s32 PS4_SYSV_ABI posix_msync(void* addr, u64 len, s32 flags) {
    if (len == 0) {
        return 0;
    }
    const VAddr raw_addr = reinterpret_cast<VAddr>(addr);
    if (addr == nullptr || raw_addr + len < raw_addr) {
        *__Error() = POSIX_EINVAL;
        return -1;
    }
    const auto err = g_memory->SyncMemory(raw_addr, len, flags);
    if (err != Core::KernelError::Ok) {
        *__Error() = Core::ToErrno(err);
        return -1;
    }
    return 0;
}

s32 PS4_SYSV_ABI sceKernelMsync(void* addr, u64 len, s32 flags) {
    if (posix_msync(addr, len, flags) < 0) {
        return ErrnoToSceKernelError(*__Error());
    }
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI posix_mlockall(s32 flags) {
    if (flags == 0 || (flags & ~0x3) != 0) {
        *__Error() = POSIX_EINVAL;
        return -1;
    }
    return 0;
}

s32 PS4_SYSV_ABI sceKernelMlockall(s32 flags) {
    if (posix_mlockall(flags) < 0) {
        return ErrnoToSceKernelError(*__Error());
    }
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI posix_munlockall() {
    *__Error() = POSIX_EOPNOTSUPP;
    return -1;
}

s32 PS4_SYSV_ABI sceKernelMunlockall() {
    posix_munlockall();
    return ORBIS_KERNEL_ERROR_ENOTSUP;
}

static constexpr s32 MAX_PRT_APERTURES = 3;
static constexpr VAddr PRT_AREA_START_ADDR = 0x1000000000;
static constexpr VAddr PRT_AREA_END_ADDR = 0xfc00000000;
static std::array<std::pair<VAddr, u64>, MAX_PRT_APERTURES> PrtApertures{};

s32 PS4_SYSV_ABI sceKernelSetPrtAperture(s32 id, VAddr address, u64 size) {
    LOG_WARNING(Kernel_Vmm, "id = {}, address = {:#x}, size = {:#x}", id, address, size);
    if (id < 0 || id >= MAX_PRT_APERTURES || !Common::Is16KBAligned(address) ||
        !Common::Is16KBAligned(size) || address < PRT_AREA_START_ADDR ||
        address >= PRT_AREA_END_ADDR || size > PRT_AREA_END_ADDR - address) {
        return ORBIS_KERNEL_ERROR_EINVAL;
    }

    PrtApertures[id] = {address, size};
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceKernelGetPrtAperture(s32 id, VAddr* address, u64* size) {
    if (id < 0 || id >= MAX_PRT_APERTURES) {
        return ORBIS_KERNEL_ERROR_EINVAL;
    }

    std::tie(*address, *size) = PrtApertures[id];
    return ORBIS_OK;
}

void InitMemoryRuntime() {
    static std::once_flag devices_once;
    std::call_once(devices_once, [] {
        g_memory = Core::Memory::Instance();

        auto* h = Common::Singleton<Core::FileSys::HandleTable>::Instance();

        g_dmem_fd = h->CreateHandle();
        g_dmem_device = Core::Devices::DmemDevice::Create(g_dmem_fd, nullptr, 0, 0);
        auto* file = h->GetFile(g_dmem_fd);
        file->is_opened = true;
        file->type = Core::FileSys::FileType::Device;
        file->device = g_dmem_device;

        g_blockpool_fd = h->CreateHandle();
        g_blockpool_device = Core::Devices::BlockpoolDevice::Create(g_blockpool_fd, nullptr, 0, 0);
        file = h->GetFile(g_blockpool_fd);
        file->is_opened = true;
        file->type = Core::FileSys::FileType::Blockpool;
        file->device = g_blockpool_device;
    });
}

void RegisterMemory(HleModuleDefinition& module) {
    module.AddLibrary("libkernel_dmem_aliasing2", 1, "libkernel");
    module.AddLibrary("libkernel", 1, "libkernel");
    module.AddLibrary("libkernel_avlfmem", 1, "libkernel");
    module.AddLibrary("libScePosix", 1, "libkernel");
    InitMemoryRuntime();

    auto& lib_dmem_aliasing2 = module.AddLibrary("libkernel_dmem_aliasing2", 1, "libkernel");
    lib_dmem_aliasing2.Export<&sceKernelEnableDmemAliasing>("usHTMoFoBTM");

    auto& lib = module.AddLibrary("libkernel", 1, "libkernel");
    lib.Export<&sceKernelEnableDmemAliasing>("usHTMoFoBTM");
    lib.Export<&sceKernelAllocateDirectMemory>("rTXw65xmLIA");
    lib.Export<&sceKernelAllocateMainDirectMemory>("B+vc2AO2Zrc");
    lib.Export<&sceKernelAvailableDirectMemorySize>("C0f7TJcbfac");
    lib.Export<&sceKernelCheckedReleaseDirectMemory>("hwVSPCmp5tM");
    lib.Export<&sceKernelVirtualQuery>("rVjRvHJ0X6c");
    lib.Export<&sceKernelReserveVirtualRange>("7oxv3PPCumo");
    lib.Export<&sceKernelGetDirectMemoryType>("BC+OG5m9+bw");
    lib.Export<&sceKernelGetDirectMemorySize>("pO96TwzOm5E");
    lib.Export<&sceKernelIsStack>("yDBwVAolDgg");
    lib.Export<&sceKernelIsAddressSanitizerEnabled>("jh+8XiK4LeE");
    lib.Export<&sceKernelMapNamedDirectMemory>("NcaWUxfMNIQ");
    lib.Export<&sceKernelMapDirectMemory>("L-Q3LEjIbgA");
    lib.Export<&sceKernelMapDirectMemory2>("BQQniolj9tQ");
    lib.Export<&sceKernelInternalMapDirectMemory>("xAKAe6kFk90");
    lib.Export<&sceKernelInternalMapNamedDirectMemory>("0ttVHjPWLsE");
    lib.Export<&sceKernelQueryMemoryProtection>("WFcfL2lzido");
    lib.Export<&sceKernelDirectMemoryQuery>("BHouLQzh0X0");
    lib.Export<&sceKernelReleaseDirectMemory>("MBuItvba6z8");
    lib.Export<&sceKernelMmap>("PGhQHd-dzv8");
    lib.Export<&sceKernelMunmap>("cQke9UuBQOk");
    lib.Export<&sceKernelMapNamedFlexibleMemory>("mL8NDH86iQI");
    lib.Export<&sceKernelMapNamedSystemFlexibleMemory>("kc+LEEIYakc");
    lib.Export<&sceKernelAvailableFlexibleMemorySize>("aNz11fnnzi4");
    lib.Export<&sceKernelMapFlexibleMemory>("IWIBBdTHit4");
    lib.Export<&_sceKernelRtldSetApplicationHeapAPI>("p5EcQeEeJAE");
    lib.Export<&sceKernelBatchMap>("2SKEx6bSq-4");
    lib.Export<&sceKernelBatchMap2>("kBJzF8x4SyE");
    lib.Export<&sceKernelSetVirtualRangeName>("DGMG3JshrZU");
    lib.Export<&sceKernelClearVirtualRangeName>("mkgXxsoxWHg");
    lib.Export<&sceKernelConfiguredFlexibleMemorySize>("n1-v6FgU7MQ");
    lib.Export<&sceKernelMprotect>("vSMAm3cxYTY");
    lib.Export<&posix_mprotect>("YQOfxL4QfeU");
    lib.Export<&sceKernelMtypeprotect>("9bfdLIyuwCY");

    auto& lib_avlfmem = module.AddLibrary("libkernel_avlfmem", 1, "libkernel");
    lib_avlfmem.Export<&sceKernelAvailableFlexibleMemorySize>("aNz11fnnzi4");

    auto& lib_posix = module.AddLibrary("libScePosix", 1, "libkernel");
    lib_posix.Export<&posix_mprotect>("YQOfxL4QfeU");

    // Memory pool
    lib.Export<&sceKernelMemoryPoolExpand>("qCSfqDILlns");
    lib.Export<&sceKernelMemoryPoolReserve>("pU-QydtGcGY");
    lib.Export<&sceKernelMemoryPoolCommit>("Vzl66WmfLvk");
    lib.Export<&sceKernelMemoryPoolDecommit>("LXo1tpFqJGs");
    lib.Export<&sceKernelMemoryPoolBatch>("YN878uKRBbE");
    lib.Export<&sceKernelMemoryPoolMove>("e1GIcX4AlY4");
    lib.Export<&sceKernelMemoryPoolGetBlockStats>("bvD+95Q6asU");
    lib.Export<&blockpool_open>("JVgZfJt3ZqQ");
    lib.Export<&blockpool_map>("99XpfyBTg9c");
    lib.Export<&blockpool_unmap>("KZchfealTT4");
    lib.Export<&blockpool_batch>("-pOg5A6Yr6g");
    lib.Export<&sceKernelProtectDirectMemory>("k1jIkFHa9OU");
    lib.Export<&sceKernelProtectDirectMemoryForPID>("cBp0Ad-24LA");
    lib.Export<&posix_mmap>("BPE9s9vQQXo");
    lib.Export<&posix_munmap>("UqDGjXA5yUM");
    lib.Export<&sceKernelMlock>("3k6kx-zOOSQ");
    lib.Export<&posix_mlock>("mTBZfEal2Bw");
    lib.Export<&sceKernelMunlock>("xQIIfJ860sk");
    lib.Export<&posix_munlock>("OG4RsDwLguo");
    lib.Export<&posix_mlockall>("x7g7Ebeo8-U");
    lib.Export<&sceKernelMlockall>("EfqmKkirJF0");
    lib.Export<&posix_munlockall>("NpLBpgVV7PU");
    lib.Export<&sceKernelMunlockall>("lvD71jP2Mnk");
    lib.Export<&sceKernelReleaseFlexibleMemory>("teiItL2boFw");
    lib.Export<&posix_madvise>("Jahsnh4KKkg");
    lib.Export<&posix_mincore>("+hFjyohmOU0");
    lib.Export<&posix_msync>("tZY4+SZNFhA");
    lib.Export<&sceKernelMsync>("DkNebxmJyVI");

    lib_posix.Export<&posix_mmap>("BPE9s9vQQXo");
    lib_posix.Export<&posix_munmap>("UqDGjXA5yUM");
    lib_posix.Export<&posix_mlock>("mTBZfEal2Bw");
    lib_posix.Export<&posix_munlock>("OG4RsDwLguo");
    lib_posix.Export<&posix_mlockall>("x7g7Ebeo8-U");
    lib_posix.Export<&posix_munlockall>("NpLBpgVV7PU");
    lib_posix.Export<&posix_madvise>("Jahsnh4KKkg");
    lib_posix.Export<&posix_mincore>("+hFjyohmOU0");
    lib_posix.Export<&posix_msync>("tZY4+SZNFhA");

    // PRT memory management
    lib.Export<&sceKernelSetPrtAperture>("BohYr-F7-is");
    lib.Export<&sceKernelGetPrtAperture>("L0v2Go5jOuM");
}

} // namespace Libraries::Kernel
