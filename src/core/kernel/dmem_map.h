// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <atomic>
#include <memory>
#include <mutex>

#include "common/enum.h"
#include "common/types.h"
#include "core/kernel/errno.h"
#include "core/kernel/rmap_splay_tree.h"
#include "core/kernel/splay_tree.h"

namespace Vulkan {
class Rasterizer;
}

namespace Core {

class MemoryManager;

enum class DmemAliasingMode : u32 {
    None = 0,
    AllowAll = 1,
    AllowGpuReadAliases = 2,
    AllowCpuAliases = 4,
};
DECLARE_ENUM_FLAG_OPERATORS(DmemAliasingMode)

enum class DmemMemoryType : s32 {
    Invalid = -1,
    WbOnion = 0,
    WbOnionNonVolatile = 1,
    WcGarlicVolatile = 2,
    WcGarlic = 3,
    WtOnionVolatile = 4,
    WtOnionNonVolatile = 5,
    WpOnionVolatile = 6,
    WpOnionNonVolatile = 7,
    UcGarlicVolatile = 8,
    UcGarlicNonVolatile = 9,
    WbGarlic = 10,
};

constexpr bool IsWriteBackType(DmemMemoryType mtype) {
    return mtype == DmemMemoryType::WbOnion || mtype == DmemMemoryType::WbOnionNonVolatile ||
           mtype == DmemMemoryType::WtOnionVolatile ||
           mtype == DmemMemoryType::WtOnionNonVolatile ||
           mtype == DmemMemoryType::WpOnionVolatile ||
           mtype == DmemMemoryType::WpOnionNonVolatile || mtype == DmemMemoryType::WbGarlic;
}

struct DmemRmapEntry : RmapNode {};

struct DmemRmapTraits {
    using EntryType = DmemRmapEntry;

    static RmapNode* GetNode(DmemRmapEntry* entry) {
        return static_cast<RmapNode*>(entry);
    }
    static DmemRmapEntry* FromNode(RmapNode* node) {
        return static_cast<DmemRmapEntry*>(node);
    }
};

class VmMap;

struct DmemRmap {
    using Tree = RmapSplayTree<DmemRmapTraits>;

    DmemRmap* next{};
    VmMap* vmspace{};
    Tree tree;
    std::atomic<s32> ref_count{1};

    void Reference() {
        ref_count.fetch_add(1, std::memory_order_relaxed);
    }
    bool Dereference() {
        return ref_count.fetch_sub(1, std::memory_order_acq_rel) == 1;
    }
};

struct DmemEntry : SplayTreeNode {
    PAddr start{};
    PAddr end{};
    DmemMemoryType mtype{-1};
    s32 owner_pid{0};
    u8 budget_id{0xFF};
    u8 control_count{};
    u32 allowed_prot{0x37};
    bool is_free{true};

    u64 Size() const {
        return end - start;
    }
    bool IsAllocated() const {
        return mtype >= DmemMemoryType::WbOnion;
    }
};

struct DmemSplayTraits {
    using EntryType = DmemEntry;
    static SplayTreeNode* GetNode(DmemEntry* entry) {
        return static_cast<SplayTreeNode*>(entry);
    }
    static DmemEntry* FromNode(SplayTreeNode* node) {
        return static_cast<DmemEntry*>(node);
    }
    static u64 GetStart(const DmemEntry* entry) {
        return entry->start;
    }
    static u64 GetEnd(const DmemEntry* entry) {
        return entry->end;
    }
};

struct VmMapEntry;
struct VmObject;

enum class MemoryProt : u8;
enum class MemoryMapFlags : u32;

class AddressSpace;

class DmemManager {
public:
    static constexpr PAddr DMEM_MAX_ADDRESS = 0x5000000000ULL;
    static constexpr PAddr VSH_DMEM_BASE = 0x200000000ULL;
    static constexpr u64 VSH_DMEM_SIZE = 0x20000000ULL;
    static constexpr u64 PAGE_SIZE = 0x4000;
    static constexpr u32 PAGE_SHIFT = 14;

    using Tree = SplayTree<DmemSplayTraits>;

    DmemManager(AddressSpace& impl_) : impl{impl_} {}
    ~DmemManager() = default;

    DmemManager(const DmemManager&) = delete;
    DmemManager& operator=(const DmemManager&) = delete;

    void SetRasterizer(Vulkan::Rasterizer* rasterizer_) {
        rasterizer = rasterizer_;
    }

    u64 GetTotalSize() const {
        return m_total_size;
    }

    void SetAliasing(DmemAliasingMode mode) {
        m_aliasing_mode |= mode;
    }

    bool ChecksGpuWriteAlias() const {
        return False(m_aliasing_mode & DmemAliasingMode::AllowAll) &&
               True(m_aliasing_mode & DmemAliasingMode::AllowGpuReadAliases);
    }

    template <typename Func>
    void ForEachEntry(Func&& func) {
        std::scoped_lock lock{m_mutex};
        for (auto it = m_tree.begin(); it != m_tree.end(); ++it) {
            func(*it);
        }
    }

    std::shared_ptr<VmObject>& GetDmemObject() {
        return m_dmem_object;
    }

    void Init(u64 dmem_size, bool enable_vsh_partition = false);

    KernelError Allocate(PAddr search_start, PAddr search_end, u64 size, u64 alignment, u32 mtype,
                         PAddr* out_addr);

    KernelError Free(PAddr start, u64 size, bool is_checked);

    void FreeByPid(s32 pid);

    KernelError MapDirectMemory(VmMap& map, VAddr* out_addr, u64 size, DmemMemoryType mtype,
                                MemoryProt prot, MemoryMapFlags flags, PAddr phys_addr,
                                u32 alignment_shift);

    void RmapInsert(VmMap* vmspace, VAddr start, VAddr end, PAddr phys_offset);

    void RmapDelete(VmMap* vmspace, VAddr start, VAddr end, PAddr phys_offset);

    KernelError Query(PAddr addr, bool find_next, PAddr* start_out, PAddr* end_out, s32* mtype_out);

    KernelError QueryAvailable(PAddr search_start, PAddr search_end, u64 alignment,
                               PAddr* phys_addr_out, u64* size_out);

    void UpdateMtype(PAddr phys_start, PAddr phys_end, DmemMemoryType new_mtype);

    KernelError GetDirectMemoryType(PAddr addr, s32* mtype_out, PAddr* start_out, PAddr* end_out);

    KernelError SetDirectMemoryType(PAddr addr, u64 size, s32 mtype);

    KernelError Protect(PAddr start, u64 size, s32 pid, u32 prot);

    bool IsDmemBackingValid(PAddr addr, u64 size, DmemMemoryType mtype_override, MemoryProt prot,
                            MemoryMapFlags flags, MemoryProt* max_prot);

    bool IncludesWbGarlicMemory(PAddr addr, u64 size);

    bool CheckRmapAlias(PAddr phys_start, PAddr phys_end, VAddr vstart, VAddr vend);

    bool CheckGpuWriteAlias(VmMap& map, VmMapEntry& entry, VAddr protect_end);

private:
    void Split(Tree::iterator entry, PAddr addr);

    PAddr PartitionEnd(PAddr search_start) const;

    void SimplifyDmemEntry(Tree::iterator entry);

    void UnmapPhysical(PAddr start, PAddr end);

    void FreeEntry(Tree::iterator entry);

    DmemRmap* FindRmap(VmMap* vmspace);

    DmemRmap* FindOrCreateRmap(VmMap* vmspace);

    void UnlinkRmap(DmemRmap* rmap);

private:
    AddressSpace& impl;
    Vulkan::Rasterizer* rasterizer;

    Tree m_tree;
    DmemEntry m_header;
    DmemEntry m_vsh_barrier;
    DmemEntry m_sentinel;

    std::mutex m_mutex;
    std::mutex m_rmap_mutex;

    DmemRmap* m_rmap_head{};
    std::shared_ptr<VmObject> m_dmem_object;

    u64 m_total_size{};
    bool m_has_vsh_partition{};
    DmemAliasingMode m_aliasing_mode{};
    u32 m_entry_count{};
};

} // namespace Core