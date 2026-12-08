// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <bit>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>

#include "common/singleton.h"
#include "common/types.h"
#include "core/kernel/address_space.h"
#include "core/kernel/blockpool.h"
#include "core/kernel/budget.h"
#include "core/kernel/dmem_map.h"
#include "core/kernel/flexible_pool.h"
#include "core/kernel/vm_map.h"

namespace Vulkan {
class Rasterizer;
}

namespace Libraries::Kernel {
struct OrbisQueryInfo;
}

namespace Core::Devtools::Widget {
class MemoryMapViewer;
}

namespace Core {

constexpr u64 DEFAULT_MAPPING_BASE = 0x200000000;
constexpr u64 GUEST_PAGE_BITS = 14;
constexpr u64 GUEST_PAGE_SIZE = 1ULL << GUEST_PAGE_BITS;

struct Proc;

class MemoryManager {
    static constexpr u64 PAGE_SIZE = 0x4000;
    static constexpr u64 PAGE_MASK = PAGE_SIZE - 1;

public:
    explicit MemoryManager();
    ~MemoryManager();

    void SetRasterizer(Vulkan::Rasterizer* rasterizer_) {
        blockpool.SetRasterizer(rasterizer_);
        vm_map.SetRasterizer(rasterizer_);
        dmem.SetRasterizer(rasterizer_);
        rasterizer = rasterizer_;
    }

    AddressSpace& GetAddressSpace() {
        return impl;
    }

    void SetSdkVersion(u32 version) {
        sdk_version = version;
        vm_map.SetSdkVersion(version);
    }

    Blockpool& GetBlockpool() {
        return blockpool;
    }

    DmemManager& GetDmemManager() {
        return dmem;
    }

    FlexibleMemoryPool& GetFlexiblePool() {
        return flex_pool;
    }

    VmMap& GetVmMap() {
        return vm_map;
    }

    BudgetState& GetBudget() {
        return budget;
    }

    u64 GetTotalDirectSize() const;

    u64 GetTotalFlexibleSize() const {
        return total_flexible_size;
    }

    u64 GetAvailableFlexibleSize() const {
        return budget.GetAvailableMlock(BudgetPtype::BigApp);
    }

    u64 GetBigAppMaxFmemSize() const {
        return bigapp_max_fmem_size;
    }

    bool IsSelfLoading() const {
        return self_loading;
    }

    void SetBigAppLimits(u64 size, bool force = false);

    void GrowBigAppFmem(u64 delta);

    VAddr SystemReservedVirtualBase() noexcept {
        return impl.SystemReservedVirtualBase();
    }

    bool IsValidGpuMapping(VAddr virtual_addr, u64 size) {
        // The PS4's GPU can only handle 40 bit addresses.
        const VAddr max_gpu_address{0x10000000000};
        return virtual_addr + size < max_gpu_address;
    }

    bool IsValidMapping(const VAddr virtual_addr, const u64 size = 0) {
        if (virtual_addr < vm_map.MinOffset() || virtual_addr >= vm_map.MaxOffset()) {
            return false;
        }
        return size <= vm_map.MaxOffset() - virtual_addr;
    }

    bool TryWriteBacking(void* address, const void* data, u64 size);

    void CopySparseMemory(VAddr source, u8* dest, u64 size);

    KernelError SetupMemoryRegions(Proc& process, u64 flexible_size, bool use_extended_mem1,
                                   bool use_extended_mem2);

    KernelError MapMemory(VAddr* out_addr, u64 size, MemoryProt prot, MemoryMapFlags flags, s32 fd,
                          u64 offset, std::string_view name);

    KernelError UnmapMemory(VAddr virtual_addr, u64 size);

    KernelError MapDirectMemory(VAddr* out_addr, u64 size, DmemMemoryType mtype, MemoryProt prot,
                                MemoryMapFlags flags, PAddr phys_addr, u32 alignment_shift);

    KernelError PoolMap(VAddr virtual_addr, u64 size, MemoryProt prot, s32 mtype);

    KernelError PoolUnmap(VAddr virtual_addr, u64 size);

    KernelError PoolMove(VAddr dest_addr, VAddr src_addr, u64 size);

    KernelError Mincore(VAddr addr, u64 len, u8* vec);

    KernelError SyncMemory(VAddr addr, u64 len, s32 flags);

    KernelError QueryProtection(VAddr addr, VAddr* start, VAddr* end, u32* prot,
                                VmEntryFlags* eflags = nullptr);

    KernelError Protect(VAddr start, u64 size, MemoryProt new_prot);

    KernelError ProtectType(VAddr start, u64 size, DmemMemoryType new_mtype, MemoryProt new_prot);

    KernelError VirtualQuery(VAddr addr, s32 flags,
                             ::Libraries::Kernel::OrbisVirtualQueryInfo* info);

    void NameVirtualRange(VAddr virtual_addr, u64 size, std::string_view name);

    void InvalidateMemory(VAddr addr, u64 size) const;

    void ReleaseProcessMemory(s32 pid);

private:
    VAddr DefaultMappingBase();

    AddressSpace impl;
    BudgetState budget;
    Blockpool blockpool;
    DmemManager dmem;
    VmMap vm_map;
    FlexibleMemoryPool flex_pool;
    std::mutex vnode_mutex;
    std::unordered_map<std::string, std::weak_ptr<VmObject>> vnode_objects;
    Vulkan::Rasterizer* rasterizer;
    u64 total_direct_size{};
    u64 total_flexible_size{};
    u64 bigapp_memory{};
    u64 bigapp_max_fmem_size{};
    u64 game_fmem_size{};
    u64 dmem_limit{};
    bool self_loading{true};
    s32 sdk_version{};

    friend class ::Core::Devtools::Widget::MemoryMapViewer;
};

using Memory = Common::Singleton<MemoryManager>;

} // namespace Core
