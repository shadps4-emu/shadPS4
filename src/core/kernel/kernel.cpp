// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <bit>
#include "common/alignment.h"
#include "common/assert.h"
#include "common/elf_info.h"
#include "core/emulator_settings.h"
#include "core/file_sys/fs.h"
#include "core/kernel/kernel.h"
#include "core/kernel/process.h"
#include "core/libraries/kernel/kernel.h"
#include "core/libraries/kernel/memory.h"
#include "core/libraries/kernel/process.h"
#include "core/libraries/libs.h"
#include "video_core/renderer_vulkan/vk_rasterizer.h"

namespace Core {

static KernelError ResourceShortageError(u32 sdk_version) {
    return sdk_version >= Common::ElfInfo::FW_350 ? KernelError::NoMem : KernelError::Inval;
}

MemoryManager::MemoryManager()
    : blockpool{impl}, dmem{impl}, vm_map{impl, dmem, blockpool, budget, flex_pool} {
    sdk_version = Common::ElfInfo::Instance().CompiledSdkVer();

    // Construct vma_map using the regions reserved by the address space
    vm_map.Init(impl.GetUsableRegions(), sdk_version);
    flex_pool.Init(ORBIS_KERNEL_TOTAL_MEM, 8_GB - ORBIS_KERNEL_TOTAL_MEM);
    const bool is_neo = ::Libraries::Kernel::sceKernelIsNeoMode();
    const bool is_devkit = EmulatorSettings.IsDevKit();
    bigapp_memory = is_neo ? ORBIS_KERNEL_TOTAL_MEM_PRO : ORBIS_KERNEL_TOTAL_MEM;
    if (is_devkit) {
        bigapp_memory = is_neo ? ORBIS_KERNEL_TOTAL_MEM_DEV_PRO : ORBIS_KERNEL_TOTAL_MEM_DEV;
    }
    const s32 extra_dmem = EmulatorSettings.GetExtraDmemInMBytes();
    const s32 extra_fmem = EmulatorSettings.GetExtraFmemInMBytes();
    bigapp_memory += extra_dmem * 1_MB + extra_fmem * 1_MB;
    bigapp_max_fmem_size = ORBIS_KERNEL_FLEXIBLE_MEMORY_SIZE + extra_fmem * 1_MB;

    budget.SetMallocLimit(BudgetPtype::System, ORBIS_SYSTEM_MALLOC_LIMIT);
    budget.SetMlockLimit(BudgetPtype::System,
                         is_devkit ? ORBIS_SYSTEM_MLOCK_LIMIT_DEV : ORBIS_SYSTEM_MLOCK_LIMIT);
    SetBigAppLimits(ORBIS_KERNEL_FLEXIBLE_MEMORY_BASE, true);
}

MemoryManager::~MemoryManager() = default;

u64 MemoryManager::GetTotalDirectSize() const {
    const auto* process = TryCurProc();
    return process ? process->direct_memory_size.value_or(total_direct_size) : total_direct_size;
}

u64 MemoryManager::GetTotalFlexibleSize() const {
    const auto* process = TryCurProc();
    return process ? process->flexible_memory_size.value_or(total_flexible_size)
                   : total_flexible_size;
}

u64 MemoryManager::GetAvailableFlexibleSize() const {
    const auto* process = TryCurProc();
    if (process && process->flexible_memory_size) {
        return budget.GetAvailableProcessMlock(process->pid, BudgetPtype::BigApp);
    }
    return std::min(budget.GetAvailableMlock(BudgetPtype::BigApp), total_flexible_size);
}

VAddr MemoryManager::DefaultMappingBase() {
    const auto* process = TryCurProc();
    if (process && process->p_dynlib.is_system_proc && PrimaryProc().p_dynlib.is_system_proc) {
        return impl.SystemReservedVirtualBase() + PAGE_SIZE;
    }
    return DEFAULT_MAPPING_BASE;
}

void MemoryManager::SetBigAppLimits(u64 size, bool force) {
    if (!force && game_fmem_size == size) {
        return;
    }
    game_fmem_size = size;
    dmem_limit = bigapp_memory > size ? bigapp_memory - size : 0;
    total_direct_size = dmem_limit;
    total_flexible_size =
        size > ORBIS_KERNEL_FLEXIBLE_MEMORY_BASE ? size - ORBIS_KERNEL_FLEXIBLE_MEMORY_BASE : 0;
    budget.SetDmemLimit(BudgetPtype::BigApp, dmem_limit);
    budget.SetMlockLimit(BudgetPtype::BigApp, total_flexible_size);
    budget.SetMallocLimit(BudgetPtype::BigApp, game_fmem_size);
}

void MemoryManager::GrowBigAppFmem(u64 delta) {
    if (!self_loading || delta == 0) {
        return;
    }
    const u64 next = std::min(game_fmem_size + delta, bigapp_max_fmem_size);
    SetBigAppLimits(next);
}

KernelError MemoryManager::SetupMemoryRegions(Proc& process, u64 flexible_size,
                                              bool use_extended_mem1, bool use_extended_mem2) {
    // Calculate actual direct and flexible memory sizes
    const bool is_neo = ::Libraries::Kernel::sceKernelIsNeoMode();
    auto total_size = is_neo ? ORBIS_KERNEL_TOTAL_MEM_PRO : ORBIS_KERNEL_TOTAL_MEM;
    if (EmulatorSettings.IsDevKit()) {
        total_size = is_neo ? ORBIS_KERNEL_TOTAL_MEM_DEV_PRO : ORBIS_KERNEL_TOTAL_MEM_DEV;
    }
    s32 extra_dmem = EmulatorSettings.GetExtraDmemInMBytes();
    if (extra_dmem != 0) {
        LOG_WARNING(Kernel_Vmm,
                    "extraDmemInMbytes is {} MB! Old Direct Size: {:#x} -> New Direct Size: {:#x}",
                    extra_dmem, total_size, total_size + extra_dmem * 1_MB);
        total_size += extra_dmem * 1_MB;
    }
    s32 extra_fmem = EmulatorSettings.GetExtraFmemInMBytes();
    if (extra_fmem != 0) {
        LOG_WARNING(Kernel_Vmm, "extraFmemInMbytes is {} MB! Old Size: {:#x} -> New Size: {:#x}",
                    extra_fmem, ORBIS_KERNEL_FLEXIBLE_MEMORY_SIZE,
                    ORBIS_KERNEL_FLEXIBLE_MEMORY_SIZE + extra_fmem * 1_MB);
        total_size += extra_fmem * 1_MB;
        flexible_size += extra_fmem * 1_MB;
    }
    const u64 max_direct_size = total_size - ORBIS_KERNEL_FLEXIBLE_MEMORY_BASE;
    if (!use_extended_mem1 && is_neo) {
        total_size -= 256_MB;
    }
    if (!use_extended_mem2 && !is_neo) {
        total_size -= 128_MB;
    }

    if (&process != &PrimaryProc()) {
        const u64 direct_size = total_size > flexible_size ? total_size - flexible_size : 0;
        const u64 child_flexible_size = flexible_size > ORBIS_KERNEL_FLEXIBLE_MEMORY_BASE
                                            ? flexible_size - ORBIS_KERNEL_FLEXIBLE_MEMORY_BASE
                                            : 0;
        process.direct_memory_size = std::min(direct_size, dmem.GetTotalSize());
        process.flexible_memory_size = child_flexible_size;
        budget.SetProcessMlockLimit(process.pid, child_flexible_size);
        return KernelError::Ok;
    }

    if (flexible_size < game_fmem_size) {
        LOG_ERROR(Kernel_Vmm, "Executable/stack fmem size ({:#x}) exceeds specified FMEM ({:#x})",
                  game_fmem_size, flexible_size);
        return KernelError::NoMem;
    }

    bigapp_memory = total_size;
    self_loading = false;
    SetBigAppLimits(flexible_size, true);

    const bool is_system_primary =
        Core::PrimaryProc().process_type == Libraries::Kernel::ORBIS_KERNEL_PROCESS_TYPE_SYSTEM;
    const bool enable_vsh_partition =
        is_system_primary && total_direct_size < DmemManager::VSH_DMEM_BASE;
    if (is_system_primary) {
        budget.SetMlockLimit(BudgetPtype::System, flex_pool.GetTotalSize());
        budget.SetMlockLimit(BudgetPtype::BigApp, flex_pool.GetTotalSize());
    }

    const u64 direct_capacity =
        enable_vsh_partition ? std::min(max_direct_size, DmemManager::VSH_DMEM_BASE - PAGE_SIZE)
                             : total_direct_size;
    dmem.Init(direct_capacity, enable_vsh_partition);

    LOG_INFO(Kernel_Vmm, "Configured memory regions: flexible size = {:#x}, direct size = {:#x}",
             total_flexible_size, total_direct_size);
    return KernelError::Ok;
}

void MemoryManager::CopySparseMemory(VAddr virtual_addr, u8* dest, u64 size) {
    const auto& backing_pages = impl.BackingPages();
    while (size) {
        const u64 page = virtual_addr >> GUEST_PAGE_BITS;
        const u64 offset_in_page = virtual_addr % GUEST_PAGE_SIZE;
        const u64 copy_size = std::min<u64>(GUEST_PAGE_SIZE - offset_in_page, size);
        if (auto* entry = backing_pages.find(page); entry && *entry) {
            std::memcpy(dest, *entry + offset_in_page, copy_size);
        } else {
            std::memset(dest, 0, copy_size);
        }
        size -= copy_size;
        virtual_addr += copy_size;
        dest += copy_size;
    }
}

bool MemoryManager::TryWriteBacking(void* address, const void* data, u64 size) {
    const auto& backing_pages = impl.BackingPages();
    VAddr virtual_addr = std::bit_cast<VAddr>(address);
    const auto* src = static_cast<const u8*>(data);
    bool written = false;
    while (size) {
        const u64 page = virtual_addr >> GUEST_PAGE_BITS;
        const u64 offset_in_page = virtual_addr % GUEST_PAGE_SIZE;
        const u64 copy_size = std::min<u64>(GUEST_PAGE_SIZE - offset_in_page, size);
        if (auto* entry = backing_pages.find(page); entry && *entry) {
            std::memcpy(*entry + offset_in_page, src, copy_size);
            written = true;
        }
        size -= copy_size;
        virtual_addr += copy_size;
        src += copy_size;
    }
    return written;
}

KernelError MemoryManager::MapDirectMemory(VAddr* out_addr, u64 size, s32 mtype, s32 prot,
                                           s32 flags, PAddr phys_addr, u64 alignment) {
    LOG_INFO(Kernel_Vmm,
             "in_addr = {:#x}, len = {:#x}, prot = {:#x}, flags = {:#x}, "
             "phys_addr = {:#x}, alignment = {:#x}",
             *out_addr, size, prot, flags, phys_addr, alignment);

    if (size == 0 || !Common::Is16KBAligned(size)) {
        LOG_ERROR(Kernel_Vmm, "Map size is either zero or not 16KB aligned!");
        return KernelError::Inval;
    }

    if (!Common::Is16KBAligned(phys_addr)) {
        LOG_ERROR(Kernel_Vmm, "Start address is not 16KB aligned!");
        return KernelError::Inval;
    }

    if (!Common::Is16KBAligned(*out_addr)) {
        LOG_ERROR(Kernel_Vmm, "Virtual address is not 16KB aligned!");
        return KernelError::Inval;
    }

    if (alignment != 0 && (!std::has_single_bit(alignment) || !Common::Is16KBAligned(alignment) ||
                           std::countr_zero(alignment) >= 31)) {
        LOG_ERROR(Kernel_Vmm, "Alignment value is invalid!");
        return KernelError::Inval;
    }

    constexpr auto DirectMap2Flags = MemoryMapFlags::Fixed | MemoryMapFlags::NoOverwrite |
                                     MemoryMapFlags::NoCoalesce | MemoryMapFlags::Sanitizer |
                                     MemoryMapFlags::AlignmentMask;
    if ((static_cast<u32>(flags) & ~static_cast<u32>(DirectMap2Flags)) != 0) {
        LOG_ERROR(Kernel_Vmm, "Invalid flags {:#x}", flags);
        return KernelError::Inval;
    }

    const s32 checked_prot =
        Common::ElfInfo::FW_300 <= GetGuestCompiledSdkVersion() ? prot : static_cast<u8>(prot);
    constexpr auto DirectMap2Prot = MemoryProt::CpuReadWrite | MemoryProt::GpuReadWrite;
    if ((static_cast<u32>(checked_prot) & ~static_cast<u32>(DirectMap2Prot)) != 0) {
        LOG_ERROR(Kernel_Vmm, "Invalid protection {:#x}", prot);
        return KernelError::Inval;
    }

    if (mtype < -1 || mtype > 10) {
        LOG_ERROR(Kernel_Vmm, "Invalid memory type {}", mtype);
        return KernelError::Inval;
    }

    const auto mem_prot = static_cast<MemoryProt>(checked_prot);
    const auto map_flags = static_cast<MemoryMapFlags>(flags);
    if (True(map_flags & MemoryMapFlags::Sanitizer)) {
        LOG_ERROR(Kernel_Vmm, "Sanitizer mappings require a sanitizer-enabled process");
        return KernelError::Inval;
    }
    if (True(map_flags & MemoryMapFlags::Fixed) && *out_addr == 0) {
        LOG_ERROR(Kernel_Vmm, "Fixed mapping requires a non-null address");
        return KernelError::Inval;
    }

    VAddr addr = *out_addr;
    if (addr == 0 && False(map_flags & MemoryMapFlags::Fixed)) {
        addr = DefaultMappingBase();
    }
    const u32 alignment_shift = alignment != 0 ? std::countr_zero(alignment) : 0;
    const auto error = dmem.MapDirectMemory(vm_map, &addr, size, static_cast<DmemMemoryType>(mtype),
                                            mem_prot, map_flags, phys_addr, alignment_shift);
    if (error == KernelError::Ok) {
        *out_addr = addr;
        LOG_INFO(Kernel_Vmm, "out_addr = {:#x}", *out_addr);
    }
    return error;
}

KernelError MemoryManager::PoolMap(VAddr virtual_addr, u64 size, MemoryProt prot, s32 mtype) {
    if (!Common::Is64KBAligned(virtual_addr) || !Common::Is64KBAligned(size)) {
        return KernelError::Inval;
    }

    std::shared_lock lk{vm_map.lock};

    auto [entry, found] = vm_map.LookupEntryReadOnly(virtual_addr);
    if (!found || !entry->IsBlockpool() || virtual_addr + size > entry->end) {
        LOG_ERROR(Kernel_Vmm, "Attempting to commit non-pooled memory at {:#x}", virtual_addr);
        return KernelError::Inval;
    }

    if (blockpool.HasCommittedBlocks(*entry, virtual_addr, size)) {
        return KernelError::Busy;
    }

    if (size && !blockpool.Map(*entry, virtual_addr, size, prot, mtype)) {
        return KernelError::NoMem;
    }

    return KernelError::Ok;
}

KernelError MemoryManager::PoolUnmap(VAddr virtual_addr, u64 size) {
    if (!Common::Is64KBAligned(virtual_addr) || !Common::Is64KBAligned(size)) {
        return KernelError::Inval;
    }

    std::shared_lock lk{vm_map.lock};

    auto [entry, found] = vm_map.LookupEntryReadOnly(virtual_addr);
    if (!found || !entry->IsBlockpool() || virtual_addr + size > entry->end) {
        LOG_ERROR(Kernel_Vmm, "Attempting to decommit non-pooled memory at {:#x}", virtual_addr);
        return KernelError::Inval;
    }

    if (size) {
        if (entry->IsGpuMapping()) {
            rasterizer->UnmapMemory(virtual_addr, size);
        }
        blockpool.Unmap(*entry, virtual_addr, size);
    }

    return KernelError::Ok;
}

KernelError MemoryManager::PoolMove(VAddr dest_addr, VAddr src_addr, u64 size) {
    if (!Common::Is64KBAligned(dest_addr | src_addr | size)) {
        return KernelError::Inval;
    }
    if (size == 0) {
        return KernelError::Ok;
    }
    if (dest_addr + size < dest_addr || src_addr + size < src_addr ||
        (dest_addr < src_addr + size && src_addr < dest_addr + size)) {
        return KernelError::Inval;
    }

    std::shared_lock lk{vm_map.lock};

    auto [src_entry, src_found] = vm_map.LookupEntryReadOnly(src_addr);
    auto [dst_entry, dst_found] = vm_map.LookupEntryReadOnly(dest_addr);
    if (!src_found || !src_entry->IsBlockpool() || src_addr + size > src_entry->end || !dst_found ||
        !dst_entry->IsBlockpool() || dest_addr + size > dst_entry->end) {
        return KernelError::Inval;
    }

    return blockpool.Move(*dst_entry, dest_addr, *src_entry, src_addr, size);
}

KernelError MemoryManager::Mincore(VAddr addr, u64 len, u8* vec) {
    const VAddr start = Common::AlignDownPow2(addr, PAGE_SIZE);
    const VAddr end = Common::AlignUpPow2(addr + len, PAGE_SIZE);
    if (end <= start) {
        return KernelError::NoMem;
    }

    std::shared_lock lk{vm_map.lock};
    for (VAddr cur = start; cur < end;) {
        auto [entry, found] = vm_map.LookupEntryReadOnly(cur);
        if (!found || entry->start > cur || entry->end <= cur) {
            return KernelError::NoMem;
        }
        cur = std::min(end, entry->end);
    }

    constexpr u8 InCoreBits = 0x1f;
    size_t idx = 0;
    for (VAddr cur = start; cur < end;) {
        auto [entry, found] = vm_map.LookupEntryReadOnly(cur);
        const VAddr seg_end = std::min(end, entry->end);
        const bool is_blockpool = entry->IsBlockpool();
        const bool has_object = entry->object != nullptr;
        for (VAddr page = cur; page < seg_end; page += PAGE_SIZE, ++idx) {
            if (!has_object) {
                vec[idx] = 0;
            } else if (is_blockpool) {
                const u64 blk = Blockpool::ToBlocks(page - entry->start);
                vec[idx] = entry->object->blockpool.blocks[blk].valid ? InCoreBits : 0;
            } else {
                vec[idx] = InCoreBits;
            }
        }
        cur = seg_end;
    }

    return KernelError::Ok;
}

KernelError MemoryManager::SyncMemory(VAddr addr, u64 len, s32 flags) {
    const VAddr start = Common::AlignDownPow2(addr, PAGE_SIZE);
    const VAddr end = Common::AlignUpPow2(addr + len, PAGE_SIZE);
    if (end <= start) {
        return KernelError::Inval;
    }

    constexpr s32 MsInvalidate = 0x2;
    std::shared_lock lk{vm_map.lock};
    for (VAddr cur = start; cur < end;) {
        auto [entry, found] = vm_map.LookupEntryReadOnly(cur);
        if (!found || entry->start > cur || entry->end <= cur) {
            return KernelError::NoMem;
        }
        if ((flags & MsInvalidate) != 0) {
            return KernelError::Busy;
        }
        cur = std::min(end, entry->end);
    }

    return KernelError::Ok;
}

KernelError MemoryManager::MapMemory(VAddr* out_addr, u64 size, MemoryProt prot,
                                     MemoryMapFlags flags, s32 fd, u64 offset,
                                     std::string_view name) {
    if (True(flags & MemoryMapFlags::Sanitizer) && !EmulatorSettings.IsDevKit()) {
        return KernelError::Inval;
    }

    if (size == 0) {
        return KernelError::Inval;
    }

    if (True(flags & (MemoryMapFlags::Anon | MemoryMapFlags::Void)) && (offset != 0 || fd != -1)) {
        return KernelError::Inval;
    }

    if (True(prot & MemoryProt::CpuWrite)) {
        // On PS4, read is appended to write mappings.
        prot |= MemoryProt::CpuRead;
    }

    if (True(flags & MemoryMapFlags::Stack)) {
        if ((prot & (MemoryProt::CpuReadWrite)) != MemoryProt::CpuReadWrite || fd != -1) {
            return KernelError::Inval;
        }
        flags |= MemoryMapFlags::Anon;
        offset = 0;
    }

    VAddr addr = *out_addr;
    const u64 page_offset = offset & PAGE_MASK;
    offset -= page_offset;

    size += page_offset;
    size = Common::AlignUpPow2(size, PAGE_SIZE);

    // Resolve the address hint.
    if (True(flags & MemoryMapFlags::Fixed)) {
        addr -= page_offset;
        if ((addr & PAGE_MASK) != 0) {
            return KernelError::Inval;
        }
        if (addr < vm_map.MinOffset() || addr + size > vm_map.MaxOffset()) {
            return KernelError::Inval;
        }
    } else {
        addr = (addr + PAGE_MASK) & ~PAGE_MASK;
        if (addr == 0) {
            addr = DefaultMappingBase();
        }
    }

    MemoryProt max_prot = MemoryProt::NoAccess;
    std::shared_ptr<VmObject> object = nullptr;
    std::unique_lock<std::mutex> vnode_lock;

    const auto* proc = Core::TryCurProc();
    const bool is_system_proc =
        proc != nullptr &&
        proc->process_type == Libraries::Kernel::ORBIS_KERNEL_PROCESS_TYPE_SYSTEM;

    if (True(flags & MemoryMapFlags::Void)) {
        prot = MemoryProt::NoAccess;
        max_prot = MemoryProt::NoAccess;
    } else if (True(flags & MemoryMapFlags::Anon)) {
        max_prot = MemoryProt::All;
        const BudgetPtype budget_ptype =
            (is_system_proc || True(flags & (MemoryMapFlags::System | MemoryMapFlags::Sanitizer)))
                ? BudgetPtype::System
                : BudgetPtype::BigApp;
        object = std::make_shared<VmObject>();
        object->type = VmObjectType::Default;
        object->budget_ptype = budget_ptype;
        object->size = size;
        if (!flex_pool.Allocate(size, object->anon.backing)) {
            LOG_ERROR(
                Kernel_Vmm,
                "Out of flexible memory, available flexible memory = {:#x} requested size = {:#x}",
                flex_pool.GetAvailableSize(), size);
            return ResourceShortageError(vm_map.SdkVersion());
        }
    } else {
        ASSERT(fd != -1);
        auto* table = Common::Singleton<Core::FileSys::HandleTable>::Instance();
        auto* file = table->GetFile(fd);
        if (!file) {
            return KernelError::BadF;
        }
        switch (file->type) {
        case Core::FileSys::FileType::Device: {
            max_prot = MemoryProt::All;
            if (const auto ret = file->device->mmap(offset, size, prot, &max_prot, flags, &object);
                ret != KernelError::Ok) {
                return ret;
            }
            break;
        }
        case Core::FileSys::FileType::Regular: {
            Core::FileSys::FileStat stat{};
            file->handle->Stat(stat);
            if (offset + size > Common::AlignUpPow2(stat.size, PAGE_SIZE)) {
                return KernelError::Acces;
            }
            max_prot = MemoryProt::CpuReadWrite | MemoryProt::GpuReadWrite;
            auto* host_file = file->GetHostFile();
            if (True(flags & MemoryMapFlags::Shared) &&
                (!host_file ||
                 (False(host_file->GetAccessMode() & Common::FS::FileAccessMode::Write) &&
                  False(host_file->GetAccessMode() & Common::FS::FileAccessMode::Append)))) {
                // If the file does not have write access, ensure prot does not contain write
                // permissions. On real hardware, shared mappings succeed, but the memory cannot be
                // written to. Private mappings are writable copies.
                max_prot &= ~(MemoryProt::CpuWrite | MemoryProt::GpuWrite);
            }
            // On real hardware, protections outside of max_prot are silently removed.
            prot &= max_prot;
            // Files in system folders don't count towards the budget.
            const bool is_app_file =
                file->m_guest_name.contains("app0/") || file->m_guest_name.contains("download0/");
            vnode_lock = std::unique_lock{vnode_mutex};
            auto& vnode_object = vnode_objects[file->m_host_name.generic_string()];
            object = vnode_object.lock();
            if (!object) {
                object = std::make_shared<VmObject>();
                object->type = VmObjectType::Vnode;
                object->budget_ptype =
                    (is_app_file && !is_system_proc) ? BudgetPtype::BigApp : BudgetPtype::Invalid;
                vnode_object = object;
            }
            object->ExtendSize(offset + size);
            object->vnode.file = file;
            break;
        }
        case Core::FileSys::FileType::Blockpool: {
            constexpr u32 BlockpoolMinAlignment = 21;
            const u32 alignment = GetMapAlignment(flags);
            if (alignment == 0) {
                flags |= MapAlignment(BlockpoolMinAlignment);
            } else if (alignment < BlockpoolMinAlignment) {
                return KernelError::Inval;
            }
            constexpr auto BlockpoolProt = MemoryProt::CpuReadWrite | MemoryProt::GpuReadWrite;
            if (offset != 0 || page_offset != 0 || !Common::Is2MBAligned(size) ||
                (flags & (MemoryMapFlags::Shared | MemoryMapFlags::Private)) !=
                    MemoryMapFlags::Shared ||
                (prot & BlockpoolProt) != BlockpoolProt) {
                return KernelError::Inval;
            }
            if (True(flags & MemoryMapFlags::Fixed) &&
                (!Common::Is2MBAligned(addr) ||
                 (addr < 0xff0000000ULL && addr + size > 0x7f0000000ULL))) {
                return KernelError::Inval;
            }
            max_prot = MemoryProt::All;
            object = std::make_shared<VmObject>();
            object->type = VmObjectType::Blockpool;
            object->size = size;
            object->blockpool.blocks.resize(Blockpool::ToBlocks(size));
            break;
        }
        case Core::FileSys::FileType::Directory:
            return KernelError::Inval;
        default:
            max_prot = MemoryProt::All;
            break;
        }
    }

    if (const KernelError ret =
            vm_map.MapMemory(&addr, size, prot, max_prot, flags, object, offset, name);
        ret != Core::KernelError::Ok) {
        if (True(flags & MemoryMapFlags::Anon)) {
            flex_pool.Free(object->anon.backing);
        }
        return ret;
    }

    if (object && object->type == VmObjectType::Vnode) {
        object->vnode.file = nullptr;
    }

    if (True(flags & MemoryMapFlags::Shared)) {
        vm_map.Inherit(addr, addr + size, VmInherit::Share);
    }

    if (vm_map.IsWireFuture() &&
        False(flags & (MemoryMapFlags::Void | MemoryMapFlags::Sanitizer))) {
        if (const KernelError ret =
                vm_map.Wire(addr, addr + size, VmMapWireFlags::User | VmMapWireFlags::HolesOk);
            ret != KernelError::Ok) {
            UnmapMemory(addr, size);
            return ret == KernelError::Inval ? ResourceShortageError(vm_map.SdkVersion()) : ret;
        }
    }

    if (const VAddr caller = Core::g_guest_caller_address; caller != 0) {
        vm_map.NameRange(addr, addr + size, fmt::format("anon:{:012x}", caller));
    }

    *out_addr = addr + page_offset;
    return KernelError::Ok;
}

KernelError MemoryManager::UnmapMemory(VAddr addr, u64 size) {
    std::scoped_lock lk{vm_map.lock};
    size = Common::AlignUpPow2((addr & (PAGE_SIZE - 1)) + size, PAGE_SIZE);
    addr = Common::AlignDownPow2(addr, PAGE_SIZE);
    return vm_map.Delete(addr, addr + size);
}

KernelError MemoryManager::QueryProtection(VAddr addr, VAddr* out_start, VAddr* out_end,
                                           u32* out_prot, VmEntryFlags* out_eflags) {
    addr = Common::AlignDownPow2(addr, PAGE_SIZE);
    if (addr > vm_map.MaxOffset()) {
        return KernelError::Inval;
    }

    std::shared_lock lk{vm_map.lock};

    auto [entry, found] = vm_map.LookupEntryReadOnly(addr);
    if (!found) {
        return KernelError::Acces;
    }

    VAddr start, end;
    u32 prot;

    if (!entry->IsBlockpool() || sdk_version < Common::ElfInfo::FW_1000) {
        start = entry->start;
        end = entry->end;
        prot = static_cast<u32>(entry->max_protection & entry->protection);
    } else {
        ::Libraries::Kernel::OrbisVirtualQueryInfo info;
        blockpool.Query(addr, entry->start, entry->Size(), entry->object->blockpool.blocks.data(),
                        &info);
        start = info.start;
        end = info.end;
        prot = info.protection;
    }

    if (out_start) {
        *out_start = start;
    }
    if (out_end) {
        *out_end = end;
    }
    if (out_prot) {
        *out_prot = prot;
    }
    if (out_eflags) {
        *out_eflags = entry->eflags;
    }

    return KernelError::Ok;
}

KernelError MemoryManager::Protect(VAddr start, u64 size, MemoryProt new_prot) {
    size = Common::AlignUpPow2((start & (PAGE_SIZE - 1)) + size, PAGE_SIZE);
    start = Common::AlignDownPow2(start, PAGE_SIZE);
    KernelError result = vm_map.Protect(dmem, start, start + size, new_prot, 0);
    if (result == KernelError::Ok) {
        InvalidateMemory(start, size);
    }
    return result;
}

KernelError MemoryManager::ProtectType(VAddr start, u64 size, DmemMemoryType new_mtype,
                                       MemoryProt new_prot) {
    if (new_mtype > DmemMemoryType::WbGarlic || new_mtype < DmemMemoryType::WbOnion) {
        return KernelError::Inval;
    }
    if (True(new_prot & ~MemoryProt::All)) {
        return KernelError::Inval;
    }
    const VAddr end = Common::AlignUpPow2(start + size, PAGE_SIZE);
    start = Common::AlignDownPow2(start, PAGE_SIZE);
    KernelError result = vm_map.ProtectType(dmem, start, end, new_mtype, new_prot);
    if (result == KernelError::Ok) {
        InvalidateMemory(start, size);
    }
    return result;
}

KernelError MemoryManager::VirtualQuery(VAddr addr, s32 flags,
                                        ::Libraries::Kernel::OrbisVirtualQueryInfo* info) {
    std::shared_lock lk{vm_map.lock};

    auto [entry, found] = vm_map.LookupEntryReadOnly(addr);
    if (!found) {
        if ((flags & 1) == 0 || ++entry == vm_map.GetTree().end()) {
            return KernelError::Acces;
        }
        addr = entry->start;
    }

    memset(info, 0, sizeof(*info));
    strncpy(info->name, entry->name, ::Libraries::Kernel::ORBIS_KERNEL_MAXIMUM_NAME_LENGTH);

    if (entry->IsBlockpool()) {
        blockpool.Query(addr, entry->start, entry->Size(), entry->object->blockpool.blocks.data(),
                        info);
        return KernelError::Ok;
    }

    info->start = entry->start;
    info->end = entry->end;
    info->protection = static_cast<s32>(entry->max_protection & entry->protection);
    info->memory_type = ::Libraries::Kernel::ORBIS_KERNEL_WB_ONION;

    if (entry->object) {
        if (entry->IsDmem()) {
            info->is_direct = 1;
            info->is_committed = 1;

            const u64 relofs = entry->offset - entry->start;
            addr = std::max(addr, entry->start);

            s32 memory_type;
            PAddr dmem_start, dmem_end;
            ASSERT(dmem.GetDirectMemoryType(addr + relofs, &memory_type, &dmem_start, &dmem_end) ==
                   KernelError::Ok);

            info->start = std::max<u64>(dmem_start - relofs, entry->start);
            info->end = std::min<u64>(dmem_end - relofs, entry->end);
            info->memory_type = memory_type;
            info->offset = info->start + relofs;
            LOG_DEBUG(Kernel_Vmm,
                      "start={:#x}, end={:#x}, offset={:#x}, prot={:#x}, mtype={}, is_flexible={}, "
                      "is_direct={}, is_stack={}, is_pooled={}, is_commited={}, name={}",
                      info->start, info->end, info->offset, info->protection, info->memory_type,
                      u32(info->is_flexible), u32(info->is_direct), u32(info->is_stack),
                      u32(info->is_pooled), u32(info->is_committed), info->name);
            return KernelError::Ok;
        }
        if (!entry->object->IsPageable()) {
            ASSERT(entry->object->type != VmObjectType::PhysShm);
            return KernelError::Ok;
        }
    }

    if (entry->max_protection != MemoryProt::NoAccess) {
        info->is_flexible = 1;
        info->is_committed = entry->wired_count > 0;
        info->is_stack = True(entry->eflags & (VmEntryFlags::GrowsUp | VmEntryFlags::GrowsDown));
    }

    return KernelError::Ok;
}

void MemoryManager::NameVirtualRange(VAddr start, u64 size, std::string_view name) {
    size = Common::AlignUpPow2((start & (PAGE_SIZE - 1)) + size, PAGE_SIZE);
    start = Common::AlignDownPow2(start, PAGE_SIZE);
    return vm_map.NameRange(start, start + size, name);
}

void MemoryManager::InvalidateMemory(const VAddr addr, const u64 size) const {
    if (rasterizer) {
        rasterizer->InvalidateMemory(addr, size);
    }
}

void MemoryManager::ReleaseProcessMemory(s32 pid) {
    if (pid == 0) {
        return;
    }
    dmem.FreeByPid(pid);
    vm_map.DeleteByPid(pid);
    budget.ClearProcessMlock(pid);
    std::scoped_lock vnode_lock{vnode_mutex};
    std::erase_if(vnode_objects, [](const auto& kv) { return kv.second.expired(); });
}

} // namespace Core
