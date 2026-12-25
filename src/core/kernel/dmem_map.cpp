// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include "common/alignment.h"
#include "common/assert.h"
#include "common/elf_info.h"
#include "core/kernel/address_space.h"
#include "core/kernel/dmem_map.h"
#include "core/kernel/dynlib.h"
#include "core/kernel/kernel.h"
#include "core/kernel/vm_map.h"
#include "core/libraries/kernel/threads/pthread.h"
#include "video_core/renderer_vulkan/vk_rasterizer.h"

namespace Core {

void DmemManager::Init(u64 dmem_size, bool enable_vsh_partition) {
    m_total_size = dmem_size;
    m_has_vsh_partition = enable_vsh_partition && dmem_size < VSH_DMEM_BASE;
    if (m_has_vsh_partition) {
        // Keep VSH DirectMemory above the flexible pool so system processes cannot exhaust game
        // DMEM.
        m_vsh_barrier.start = dmem_size;
        m_vsh_barrier.end = VSH_DMEM_BASE;
        m_vsh_barrier.mtype = DmemMemoryType::WbOnion;
        m_vsh_barrier.budget_id = 0xfe;
        m_vsh_barrier.is_free = false;
        m_sentinel.start = VSH_DMEM_BASE + VSH_DMEM_SIZE;
        m_sentinel.end = 0x1000000000;
        m_sentinel.is_free = true;
        m_sentinel.mtype = DmemMemoryType::Invalid;
        m_tree.Init(&m_header, 0, m_sentinel.start);
        m_tree.Link(m_tree.end(), &m_sentinel);
        m_tree.Link(m_tree.end(), &m_vsh_barrier);
        m_entry_count = 2;
    } else {
        m_sentinel.start = dmem_size;
        m_sentinel.end = 0x1000000000;
        m_sentinel.is_free = true;
        m_sentinel.mtype = DmemMemoryType::Invalid;
        m_tree.Init(&m_header, 0, dmem_size);
        m_tree.Link(m_tree.end(), &m_sentinel);
        m_entry_count = 1;
    }

    m_dmem_object = std::make_shared<VmObject>();
    m_dmem_object->type = VmObjectType::Device;
    m_dmem_object->flags |= VmObjectFlags::Dmem;
}

PAddr DmemManager::PartitionEnd(PAddr search_start) const {
    if (m_has_vsh_partition && search_start >= VSH_DMEM_BASE) {
        return std::min<PAddr>(VSH_DMEM_BASE + VSH_DMEM_SIZE, DMEM_MAX_ADDRESS);
    }
    return std::min<PAddr>(
        {m_total_size, Core::Memory::Instance()->GetTotalDirectSize(), DMEM_MAX_ADDRESS});
}

KernelError DmemManager::Allocate(PAddr search_start, PAddr search_end, u64 size, u64 alignment,
                                  u32 mtype, PAddr* out_addr) {
    if (s64(search_start) < 0 || s64(search_end) < 0 || s64(size) < 1 || 10 < mtype ||
        1 < std::popcount(alignment)) {
        return KernelError::Inval;
    }
    if (s64(alignment) < 0 || !Common::Is16KBAligned(alignment) || !Common::Is16KBAligned(size)) {
        return KernelError::Inval;
    }
    if (alignment == 0) {
        alignment = 1;
    }
    search_end = std::min(search_end, PartitionEnd(search_start));
    if (search_end <= search_start || search_end < size || search_end < (search_start + size)) {
        return KernelError::Again;
    }

    std::scoped_lock lock{m_mutex};

    auto [prev, addr] = m_tree.FindSpaceAligned(search_start, search_end, size, alignment);
    if (addr == -1) {
        return KernelError::Again;
    }

    auto* entry = new DmemEntry{};
    entry->start = addr;
    entry->end = addr + size;
    entry->mtype = static_cast<DmemMemoryType>(mtype);
    const auto* cur_proc = TryCurProc();
    entry->owner_pid = cur_proc ? cur_proc->pid : 0;
    entry->is_free = false;
    entry->budget_id = 0xff;
    auto it = m_tree.Link(prev, entry);
    SimplifyDmemEntry(it);
    SimplifyDmemEntry(std::next(it));
    m_entry_count++;
    *out_addr = addr;
    return KernelError::Ok;
}

KernelError DmemManager::Free(PAddr start, u64 size, bool is_checked) {
    if (start < 0 || size < 0 || !Common::Is16KBAligned(start) || !Common::Is16KBAligned(size)) {
        return KernelError::Inval;
    }
    if (start >= DMEM_MAX_ADDRESS) {
        return KernelError::Ok;
    }
    size = std::min<s64>(DMEM_MAX_ADDRESS - start, size);
    const PAddr end = start + size;
    if (size == 0) {
        return KernelError::Ok;
    }

    if (is_checked) {
        std::scoped_lock lock{m_mutex};
        auto [temp, found] = m_tree.LookupEntry(start);
        PAddr cursor = start;
        while (temp != m_tree.end() && cursor < end) {
            if (temp->start > cursor || temp->end <= cursor || !temp->IsAllocated()) {
                return KernelError::NoEnt;
            }
            cursor = temp->end;
            ++temp;
        }
    }

    UnmapPhysical(start, end);

    std::scoped_lock lock{m_mutex};
    auto [entry, found] = m_tree.LookupEntry(start);

    if (entry->IsAllocated() && start > entry->start && entry->end > start) {
        Split(entry, start);
        ++entry;
    } else if (entry->end <= start) {
        ++entry;
    }

    while (entry->start < end) {
        if (!entry->IsAllocated()) {
            if (entry == m_tree.end()) {
                break;
            }
            ++entry;
        } else {
            if (end < entry->end) {
                Split(entry, end);
            }
            /* Free entry */
            auto next = std::next(entry);
            FreeEntry(entry);
            entry = next;
        }
    }
    return KernelError::Ok;
}

KernelError DmemManager::MapDirectMemory(VmMap& map, VAddr* out_addr, u64 length,
                                         DmemMemoryType mtype_override, MemoryProt prot,
                                         MemoryMapFlags flags, PAddr phys_addr,
                                         u32 alignment_shift) {
    const PAddr phys_end = phys_addr + length;

    if ((phys_addr >> 36) > 4 || phys_end < phys_addr) {
        return KernelError::Inval;
    }

    std::scoped_lock lk{map.lock};

    if (False(m_aliasing_mode & DmemAliasingMode::AllowAll)) {
        std::scoped_lock lock{m_rmap_mutex};

        const s32 start_page = phys_addr >> PAGE_SHIFT;
        const s32 end_page = phys_end >> PAGE_SHIFT;

        bool has_alias = false;
        const auto has_gpu_alias = [&](MemoryProt prot_mask) {
            for (DmemRmap* rmap = m_rmap_head; rmap; rmap = rmap->next) {
                if (!rmap->vmspace || rmap->tree.IsEmpty()) {
                    continue;
                }
                for (auto& cur : rmap->tree.FindOverlappingAll(start_page, end_page)) {
                    has_alias = true;
                    const s32 os = std::max(start_page, cur.p_start_idx);
                    const s32 oe = std::min(end_page, cur.p_end_idx);
                    const VAddr alias_vaddr = cur.vaddr + u64(os - cur.p_start_idx) * PAGE_SIZE;
                    const u64 alias_size = u64(oe - os) * PAGE_SIZE;

                    auto [other, found] = map.LookupEntry(alias_vaddr);
                    if (!found) {
                        ++other;
                    }
                    while (other != map.GetTree().end() &&
                           other->start < alias_vaddr + alias_size) {
                        if (other->IsDmem2() && True(other->protection & prot_mask)) {
                            return true;
                        }
                        ++other;
                    }
                }
            }
            return false;
        };

        const bool gpu_prot = True(prot & MemoryProt::GpuReadWrite);
        const auto gpu_mask =
            True(prot & MemoryProt::GpuWrite) ? MemoryProt::GpuReadWrite : MemoryProt::GpuWrite;
        const bool gpu_conflict = has_gpu_alias(gpu_mask);
        if (has_alias) {
            if (False(m_aliasing_mode & (DmemAliasingMode::AllowGpuReadAliases |
                                         DmemAliasingMode::AllowCpuAliases))) {
                return KernelError::Busy;
            }
            if (True(m_aliasing_mode & DmemAliasingMode::AllowGpuReadAliases) && gpu_prot &&
                gpu_conflict) {
                return KernelError::Busy;
            }
            if (True(m_aliasing_mode & DmemAliasingMode::AllowCpuAliases) &&
                (gpu_prot || has_gpu_alias(MemoryProt::GpuReadWrite))) {
                return KernelError::Busy;
            }
        }
    }

    MemoryProt max_prot = MemoryProt::All;
    if (!IsDmemBackingValid(phys_addr, length, mtype_override, prot, flags, &max_prot)) {
        return KernelError::Acces;
    }

    VAddr vaddr = *out_addr;
    VAddr end = vaddr + length;
    VmMap::Tree::iterator entry;

    {
        if (True(flags & MemoryMapFlags::Fixed)) {
            if (vaddr == 0 || end < vaddr || end > map.MaxOffset()) {
                return KernelError::Inval;
            }
            if (map.FindUsable(vaddr, length) != vaddr) {
                return KernelError::NoMem;
            }
            if (False(flags & MemoryMapFlags::NoOverwrite)) {
                map.Delete(vaddr, end);
            } else {
                const auto [existing, found] = map.LookupEntry(vaddr);
                if (found) {
                    return KernelError::NoMem;
                }
                if (const auto next = std::next(existing);
                    next != map.GetTree().end() && next->start < end) {
                    return KernelError::NoMem;
                }
            }
        } else {
            u64 align = PAGE_SIZE;
            if (alignment_shift > 13) {
                align = 1ULL << alignment_shift;
            }

            vaddr = map.FindSpaceAligned(vaddr ? vaddr : DEFAULT_MAPPING_BASE, length, align);
            if (!vaddr) {
                return KernelError::NoMem;
            }
            end = vaddr + length;
        }

        if (False(flags & MemoryMapFlags::Sanitizer) && (vaddr >> 47) == 0 &&
            end > 0xfc00000000ULL && map.SdkVersion() >= Common::ElfInfo::FW_300) {
            return True(flags & MemoryMapFlags::Fixed) ? KernelError::Inval : KernelError::NoMem;
        }

        auto [prev, found] = map.LookupEntry(vaddr);

        VmEntryFlags eflags = VmEntryFlags::Dmem2;
        if (True(flags & MemoryMapFlags::NoCoalesce)) {
            eflags |= VmEntryFlags::NoCoalesce;
        }

        entry = map.Insert(prev, vaddr, end, m_dmem_object, phys_addr, prot, max_prot, eflags, "");

        RmapInsert(&map, vaddr, end, phys_addr);
    }

    {
        std::scoped_lock lock{m_mutex};

        auto [dentry, found] = m_tree.LookupEntry(phys_addr);
        PAddr cursor = phys_addr;

        while (cursor < phys_end) {
            const PAddr entry_end = std::min(dentry->end, phys_end);
            if (mtype_override != DmemMemoryType::Invalid && dentry->mtype != mtype_override) {
                if (cursor != dentry->start) {
                    Split(dentry, cursor);
                    ++dentry;
                }
                if (entry_end < dentry->end) {
                    Split(dentry, entry_end);
                }
                dentry->mtype = mtype_override;
            }

            impl.Map(vaddr + (cursor - phys_addr), entry_end - cursor, cursor);
            if (rasterizer) {
                rasterizer->RegisterMemory(vaddr + (cursor - phys_addr), entry_end - cursor);
            }

            // GPU mapping.
            if (True(prot & MemoryProt::GpuReadWrite)) {
                rasterizer->MapMemory(vaddr + (cursor - phys_addr), entry_end - cursor);
            }

            cursor = entry_end;
            ++dentry;
        }
    }

    // Simplify on success.
    map.SimplifyEntry(entry);

    *out_addr = vaddr;
    return KernelError::Ok;
}

void DmemManager::RmapInsert(VmMap* vmspace, VAddr start, VAddr end, PAddr phys_offset) {
    std::scoped_lock lock{m_rmap_mutex};
    DmemRmap* rmap = FindOrCreateRmap(vmspace);

    auto* entry = new DmemRmapEntry{};
    entry->p_start_idx = phys_offset >> PAGE_SHIFT;
    entry->p_end_idx = (end - start + phys_offset) >> PAGE_SHIFT;
    entry->vaddr = start;
    rmap->tree.Insert(entry);
    rmap->Dereference();
}

void DmemManager::RmapDelete(VmMap* vmspace, VAddr start, VAddr end, PAddr phys_offset) {
    std::scoped_lock lock{m_rmap_mutex};
    const s32 start_offset = phys_offset >> PAGE_SHIFT;
    const s32 end_offset = (end - start + phys_offset) >> PAGE_SHIFT;

    DmemRmap* rmap = FindRmap(vmspace);
    auto& tree = rmap->tree;
    if (tree.IsEmpty()) {
        return;
    }

    auto overlaps = tree.FindOverlapping(start_offset, end_offset, start);
    for (auto hit = overlaps.begin(); hit != overlaps.end(); ++hit) {
        const s32 entry_start = hit->p_start_idx;
        const s32 entry_end = hit->p_end_idx;
        if (entry_start < start_offset) {
            if (end_offset < entry_end) {
                // Middle split
                auto* new_entry = new DmemRmapEntry{};
                new_entry->vaddr = end;
                new_entry->p_start_idx = end_offset;
                new_entry->p_end_idx = entry_end;

                tree.Splay(hit);
                hit->p_end_idx = start_offset;
                tree.UpdateAug(hit);
                tree.Insert(new_entry);
            } else {
                // Overlap at end
                tree.Splay(hit);
                hit->p_end_idx = start_offset;
                tree.UpdateAug(hit);
            }
        } else {
            tree.Remove(hit);
            if (end_offset < entry_end) {
                // Overlap at start, reuse node
                hit->vaddr = end;
                hit->p_start_idx = end_offset;
                tree.Insert(std::addressof(*hit));
            } else {
                // Fully contained, free
                delete std::addressof(*hit);
            }
        }
    }
}

KernelError DmemManager::Query(PAddr addr, bool find_next, PAddr* start_out, PAddr* end_out,
                               s32* mtype_out) {
    std::scoped_lock lock{m_mutex};
    auto [entry, found] = m_tree.LookupEntry(addr);
    if (found && entry->IsAllocated()) {
        *start_out = entry->start;
        *end_out = entry->end;
        *mtype_out = static_cast<s32>(entry->mtype);
        return KernelError::Ok;
    }
    if (!find_next) {
        return KernelError::Acces;
    }
    auto next = std::next(entry);
    while (next != m_tree.end()) {
        if (next->IsAllocated()) {
            *start_out = next->start;
            *end_out = next->end;
            *mtype_out = static_cast<s32>(next->mtype);
            return KernelError::Ok;
        }
        ++next;
    }
    return KernelError::Acces;
}

KernelError DmemManager::QueryAvailable(PAddr search_start, PAddr search_end, u64 alignment,
                                        PAddr* phys_addr_out, u64* size_out) {
    if (alignment & (alignment - 1)) {
        return KernelError::Inval;
    }
    alignment = std::max(alignment, PAGE_SIZE);

    std::scoped_lock lock{m_mutex};

    const PAddr partition_end = PartitionEnd(search_start);
    PAddr astart = std::clamp<s64>(search_start, 0, partition_end);
    astart = Common::AlignUpPow2(astart, alignment);
    const PAddr limit = std::clamp<s64>(search_end, 0, partition_end);

    PAddr best_addr = 0;
    u64 best_size = 0;

    const auto update_best = [&](PAddr gap_start, PAddr gap_end) {
        PAddr aligned = Common::AlignUpPow2(gap_start, alignment);
        aligned = std::max(aligned, astart);
        gap_end = std::min(gap_end, limit);
        const u64 gap_size = gap_end - aligned;
        if (gap_end > aligned && gap_size > best_size) {
            best_size = gap_size;
            best_addr = aligned;
        }
    };

    // Splay to the search end. Check the gap between entry->end and the end its free space.
    auto [it, found] = m_tree.LookupEntry(limit);
    auto* entry = std::addressof(*it);

    if (limit >= entry->end) {
        update_best(entry->end, entry->end + entry->adj_free);
    }

    DmemEntry* left_root = m_tree.Left(entry);
    if (!left_root && astart < entry->start) {
        DmemEntry* prev = m_tree.Prev(entry);
        update_best(prev ? prev->end : 0, entry->start);
    }
    if (left_root) {
        left_root = m_tree.SubtreeSplay(left_root, astart);
        Tree::SetLeft(entry, left_root);

        if (astart < left_root->start) {
            DmemEntry* prev_of_left = m_tree.Prev(left_root);
            update_best(prev_of_left ? prev_of_left->end : 0, left_root->start);
        }
        if (Tree::AdjFree(left_root) > best_size) {
            update_best(left_root->end, left_root->end + Tree::AdjFree(left_root));
        }

        DmemEntry* stk = nullptr;
        DmemEntry* cursor = left_root;

        while (true) {
            DmemEntry* right_child;
            while ((right_child = m_tree.Right(cursor)) != nullptr &&
                   best_size < Tree::MaxFree(right_child)) {

                // SplayMaxFree the right child.
                right_child = m_tree.SubtreeSplayMaxFree(right_child);
                Tree::SetRight(cursor, right_child);

                // Now walk from right_child downward.
                while (true) {
                    cursor = right_child;

                    // Check this node's gap.
                    if (best_size < Tree::AdjFree(cursor)) {
                        update_best(cursor->end, cursor->end + Tree::AdjFree(cursor));
                    }

                    // Try left child.
                    DmemEntry* lc = m_tree.Left(cursor);
                    if (lc == nullptr || lc->max_free <= best_size) {
                        break;
                    }

                    // Push right child onto intrusive stack if viable.
                    Tree::SetTemp(cursor, stk);
                    stk = cursor;

                    // SplayMaxFree the left child, fix up pointer.
                    lc = m_tree.SubtreeSplayMaxFree(lc);
                    Tree::SetLeft(cursor, lc);
                    right_child = lc;
                }
            }

            // Pop from intrusive stack.
            if (stk == nullptr) {
                break;
            }
            DmemEntry* popped = stk;
            stk = Tree::Temp(stk);
            Tree::SetTemp(popped, nullptr);
            cursor = popped;
        }
    }

    if (best_size == 0) {
        return KernelError::NoMem;
    }
    *phys_addr_out = best_addr;
    *size_out = best_size;
    return KernelError::Ok;
}

void DmemManager::UpdateMtype(PAddr phys_start, PAddr phys_end, DmemMemoryType new_mtype) {
    std::scoped_lock lock{m_mutex};

    auto [entry, found] = m_tree.LookupEntry(phys_start);
    if (!found || entry->end <= phys_start) {
        ++entry;
    }

    if (entry != m_tree.end() && entry->mtype != new_mtype && entry->start < phys_start) {
        Split(entry, phys_start);
        ++entry;
    }

    while (entry != m_tree.end() && entry->start < phys_end) {
        if (entry->mtype != new_mtype && entry->control_count == 0) {
            if (phys_end < entry->end) {
                Split(entry, phys_end);
            }
            entry->mtype = new_mtype;
        }

        SimplifyDmemEntry(entry);
        ++entry;
    }

    if (entry != m_tree.end()) {
        SimplifyDmemEntry(entry);
    }
}

KernelError DmemManager::GetDirectMemoryType(PAddr addr, s32* mtype_out, PAddr* start_out,
                                             PAddr* end_out) {
    if (s64(addr) < 0) {
        return KernelError::Inval;
    }
    std::scoped_lock lock{m_mutex};
    auto [entry, found] = m_tree.LookupEntry(addr);
    auto& ent = *entry;
    if (!found || !entry->IsAllocated()) {
        return KernelError::NoEnt;
    }
    *mtype_out = static_cast<s32>(entry->mtype);
    if (start_out) {
        *start_out = entry->start;
    }
    if (end_out) {
        *end_out = entry->end;
    }
    return KernelError::Ok;
}

KernelError DmemManager::SetDirectMemoryType(PAddr addr, u64 size, s32 mtype) {
    std::scoped_lock lock{m_mutex};
    auto [entry, found] = m_tree.LookupEntry(addr);
    if (!found || !entry->IsAllocated()) {
        return KernelError::Inval;
    }
    const PAddr end = addr + size;
    if (entry->start < addr) {
        Split(entry, addr);
        ++entry;
    }
    while (entry != m_tree.end() && entry->start < end) {
        if (entry->end > end) {
            Split(entry, end);
        }
        entry->mtype = static_cast<DmemMemoryType>(mtype);
        ++entry;
    }
    return KernelError::Ok;
}

KernelError DmemManager::Protect(PAddr start, u64 size, s32 pid, u32 prot) {
    if ((start & 0x8000000000003fffULL) != 0 || static_cast<s64>(size) < 0 ||
        static_cast<s64>(DMEM_MAX_ADDRESS - start) <= static_cast<s64>(size) ||
        static_cast<s64>(start) >= static_cast<s64>(DMEM_MAX_ADDRESS) || (size & 0x3fffULL) != 0) {
        return KernelError::Inval;
    }
    if (size == 0) {
        return KernelError::Ok;
    }
    if (pid != 0 && !Core::FindProc(pid)) {
        return KernelError::Srch;
    }

    const PAddr end = start + size;
    std::scoped_lock lock{m_mutex};
    auto [verify_it, found] = m_tree.LookupEntry(start);
    if (!found || verify_it == m_tree.end() || verify_it->start > start ||
        verify_it->end <= start || verify_it->is_free || !verify_it->IsAllocated()) {
        return KernelError::Inval;
    }

    PAddr cursor = start;
    while (verify_it != m_tree.end() && cursor < end) {
        if (verify_it->start > cursor || verify_it->end <= cursor || verify_it->is_free ||
            !verify_it->IsAllocated()) {
            return KernelError::Inval;
        }
        cursor = verify_it->end;
        ++verify_it;
    }
    if (cursor < end) {
        return KernelError::Inval;
    }

    auto [entry, _] = m_tree.LookupEntry(start);
    if (entry->start < start) {
        Split(entry, start);
        ++entry;
    }
    auto first = entry;
    while (entry != m_tree.end() && entry->start < end) {
        if (entry->end > end) {
            Split(entry, end);
        }
        entry->allowed_prot = prot;
        ++entry;
    }
    SimplifyDmemEntry(first);
    if (entry != m_tree.end()) {
        SimplifyDmemEntry(entry);
    }
    return KernelError::Ok;
}

bool DmemManager::IsDmemBackingValid(PAddr addr, u64 size, DmemMemoryType mtype_override,
                                     MemoryProt prot, MemoryMapFlags flags, MemoryProt* max_prot) {
    std::scoped_lock lock{m_mutex};

    auto [dentry, found] = m_tree.LookupEntry(addr);
    PAddr cursor = addr;

    while (cursor < (addr + size)) {
        if (dentry->start > cursor || dentry->end <= cursor || dentry->is_free ||
            !dentry->IsAllocated()) {
            return false;
        }

        const auto effective_mtype =
            (mtype_override != DmemMemoryType::Invalid) ? mtype_override : dentry->mtype;
        if (effective_mtype == DmemMemoryType::WbGarlic &&
            (True(prot & MemoryProt::CpuWrite) ||
             (True(prot & MemoryProt::GpuWrite) && False(flags & MemoryMapFlags::WriteWbGarlic)))) {
            return false;
        }

        *max_prot &=
            static_cast<MemoryProt>(dentry->allowed_prot & static_cast<u32>(MemoryProt::All)) &
            ~MemoryProt::CpuExec;

        cursor = dentry->end;
        ++dentry;
    }

    return true;
}

bool DmemManager::IncludesWbGarlicMemory(PAddr addr, u64 size) {
    std::scoped_lock lock{m_mutex};

    const PAddr end = addr + size;
    auto [entry, found] = m_tree.LookupEntry(addr);
    if (!found) {
        ++entry;
    }

    // Walk forward through entries that overlap [addr, end).
    while (entry->start < end) {
        if (entry->mtype == DmemMemoryType::WbGarlic) {
            return true;
        }
        ++entry;
    }
    return false;
}

bool DmemManager::CheckRmapAlias(PAddr phys_start, PAddr phys_end, VAddr vstart, VAddr vend) {
    std::scoped_lock lock{m_rmap_mutex};

    const s32 start_page = phys_start >> PAGE_SHIFT;
    const s32 end_page = phys_end >> PAGE_SHIFT;

    for (auto* rmap = m_rmap_head; rmap; rmap = rmap->next) {
        if (!rmap->vmspace || rmap->tree.IsEmpty()) {
            continue;
        }
        for (auto& hit : rmap->tree.FindOverlappingAll(start_page, end_page)) {
            // Check if this rmap entry's virtual range is outside [vstart, vend).
            const VAddr rmap_vstart = hit.vaddr;
            const VAddr rmap_vend = rmap_vstart + (hit.p_end_idx - hit.p_start_idx) * PAGE_SIZE;
            if (rmap_vstart >= vend || rmap_vend <= vstart) {
                return true;
            }
        }
    }
    return false;
}

bool DmemManager::CheckGpuWriteAlias(VmMap& map, VmMapEntry& entry, VAddr protect_end) {
    if (!ChecksGpuWriteAlias()) {
        return false;
    }

    std::scoped_lock lock{m_rmap_mutex};
    auto* rmap = FindRmap(&map);
    if (!rmap) {
        return false;
    }

    const PAddr phys_start = entry.offset;
    const PAddr phys_end = entry.offset + std::min(protect_end, entry.end) - entry.start;
    const s32 start_page = static_cast<s32>(phys_start >> PAGE_SHIFT);
    const s32 end_page = static_cast<s32>(phys_end >> PAGE_SHIFT);

    auto overlaps = rmap->tree.FindOverlappingAll(start_page, end_page);
    for (auto cur = overlaps.begin(); cur != overlaps.end(); ++cur) {
        const s64 our_offset = start_page - (entry.start >> PAGE_SHIFT);
        const s64 their_offset = cur->p_start_idx - (cur->vaddr >> PAGE_SHIFT);
        if (our_offset == their_offset) {
            continue;
        }

        // Compute the overlapping virtual range in the alias.
        const s32 overlap_start = std::max(start_page, cur->p_start_idx);
        const s32 overlap_end = std::min(end_page, cur->p_end_idx);
        const VAddr alias_vaddr = cur->vaddr + (overlap_start - cur->p_start_idx) * PAGE_SIZE;
        const u64 alias_size = (overlap_end - overlap_start) * PAGE_SIZE;

        auto [other, found] = map.LookupEntry(alias_vaddr);
        if (!found) {
            ++other;
        }
        while (other->start < alias_vaddr + alias_size) {
            if (other->IsDmem() && True(other->protection & MemoryProt::GpuWrite)) {
                return true;
            }
            ++other;
        }
    }

    return false;
}

void DmemManager::Split(Tree::iterator entry, PAddr addr) {
    ASSERT(addr > entry->start && addr < entry->end);
    auto* new_entry = new DmemEntry{};
    new_entry->start = addr;
    new_entry->end = entry->end;
    new_entry->mtype = entry->mtype;
    new_entry->budget_id = entry->budget_id;
    new_entry->control_count = entry->control_count;
    new_entry->allowed_prot = entry->allowed_prot;
    new_entry->owner_pid = entry->owner_pid;
    new_entry->is_free = entry->is_free;
    entry->end = addr;
    m_tree.Link(entry, new_entry);
    m_entry_count++;
}

void DmemManager::SimplifyDmemEntry(Tree::iterator entry) {
    if (entry == m_tree.end()) {
        return;
    }
    auto prev = std::prev(entry);
    if (prev == m_tree.end()) {
        return;
    }
    if (std::addressof(*prev) == &m_vsh_barrier || std::addressof(*entry) == &m_vsh_barrier) {
        return;
    }

    if (prev->mtype != entry->mtype || prev->allowed_prot != entry->allowed_prot) {
        return;
    }
    if (prev->end != entry->start) {
        return;
    }
    if (prev->is_free != entry->is_free) {
        return;
    }
    if (prev->budget_id != entry->budget_id || prev->owner_pid != entry->owner_pid) {
        return;
    }
    if (prev->control_count != entry->control_count) {
        return;
    }

    // Absorb prev into entry.
    m_tree.UnlinkPrev(entry);
    entry->start = prev->start;
    if (auto new_prev = std::prev(entry); new_prev != m_tree.end()) {
        auto old_adj_free = new_prev->adj_free;
        m_tree.ResizeFree(new_prev);
        ASSERT(new_prev->adj_free == old_adj_free);
    }
    delete std::addressof(*prev);
}

void DmemManager::UnmapPhysical(PAddr start, PAddr end) {
    const s32 start_page = start >> PAGE_SHIFT;
    const s32 end_page = end >> PAGE_SHIFT;

    std::unique_lock rmap_lock{m_rmap_mutex};
    for (auto* rmap = m_rmap_head; rmap; rmap = rmap->next) {
        auto& tree = rmap->tree;
        if (!rmap->vmspace) {
            continue;
        }

        m_rmap_mutex.unlock();

        {
            std::scoped_lock map_lock{rmap->vmspace->lock};
            for (;;) {
                VAddr unmap_start;
                VAddr unmap_end;
                {
                    std::scoped_lock lock{m_rmap_mutex};
                    auto overlaps = tree.FindOverlappingAll(start_page, end_page);
                    const auto hit = overlaps.begin();
                    if (hit == overlaps.end()) {
                        break;
                    }

                    const s32 entry_start = hit->p_start_idx;
                    const s32 entry_end = hit->p_end_idx;

                    const s32 overlap_start = std::max(start_page, entry_start);
                    const s32 overlap_end = std::min(end_page, entry_end);

                    unmap_start = hit->vaddr + (overlap_start - entry_start) * PAGE_SIZE;
                    unmap_end = hit->vaddr + (overlap_end - entry_start) * PAGE_SIZE;
                }

                if (rmap->vmspace->Delete(unmap_start, unmap_end) != KernelError::Ok) {
                    break;
                }
            }
        }

        m_rmap_mutex.lock();
    }
}

void DmemManager::FreeEntry(Tree::iterator entry) {
    m_tree.Unlink(entry);
    delete std::addressof(*entry);
    m_entry_count--;
}

DmemRmap* DmemManager::FindRmap(VmMap* vmspace) {
    for (auto* rmap = m_rmap_head; rmap; rmap = rmap->next) {
        if (rmap->vmspace == vmspace) {
            return rmap;
        }
    }
    return nullptr;
}

DmemRmap* DmemManager::FindOrCreateRmap(VmMap* vmspace) {
    if (auto* rmap = FindRmap(vmspace)) {
        rmap->Reference();
        return rmap;
    }
    auto* rmap = new DmemRmap{};
    rmap->vmspace = vmspace;
    rmap->ref_count.store(2);
    rmap->next = m_rmap_head;

    m_rmap_head = rmap;
    return rmap;
}

void DmemManager::UnlinkRmap(DmemRmap* rmap) {
    if (m_rmap_head == rmap) {
        m_rmap_head = rmap->next;
        return;
    }
    for (auto* cur = m_rmap_head; cur; cur = cur->next) {
        if (cur->next == rmap) {
            cur->next = rmap->next;
            return;
        }
    }
}

void DmemManager::FreeByPid(s32 pid) {
    std::vector<std::pair<PAddr, u64>> ranges;
    {
        std::scoped_lock lock{m_mutex};
        for (auto it = m_tree.begin(); it != m_tree.end(); ++it) {
            if (it->IsAllocated() && it->owner_pid == pid) {
                ranges.emplace_back(it->start, it->Size());
            }
        }
    }
    for (const auto& [start, size] : ranges) {
        Free(start, size, false);
    }
}

} // namespace Core
