// SPDX-FileCopyrightText: Copyright 2024-2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <bit>
#include <cctype>
#include "common/alignment.h"
#include "common/arch.h"
#include "common/assert.h"
#include "common/logging/log.h"
#include "common/memory_patcher.h"
#include "core/cpu_patches.h"
#include "core/libraries/error_codes.h"
#include "core/loader/dwarf.h"
#include "core/memory/dynlib.h"
#include "core/memory/imgact_self.h"
#include "core/memory/kernel.h"

namespace Core {

static u64 GetAlignedSize(const elf_program_header& phdr) {
    return (phdr.p_align != 0 ? (phdr.p_memsz + (phdr.p_align - 1)) & ~(phdr.p_align - 1)
                              : phdr.p_memsz);
}

SelfBudgetInfo ClassifySelfModule(const std::filesystem::path& path, BudgetPtype process_budget) {
    SelfBudgetInfo info{};

    const auto filename = path.filename().string();
    const bool is_libc_or_fios = (filename == "libc.sprx" || filename == "libSceFios2.sprx");
    const bool is_system = path.string().contains("sys_modules");
    if (is_system && !is_libc_or_fios) {
        info.budget_ptype = BudgetPtype::System;
        info.vm_container = VmContainer::System;
        info.wire = false;
    } else {
        info.budget_ptype = process_budget;
        info.vm_container = VmContainer::Game;
        info.wire = process_budget == BudgetPtype::BigApp;
        info.skip_2mb_precheck = is_libc_or_fios;
    }
    return info;
}

u64 CalculateSelfBaseSize(const elf_header& ehdr, std::span<const elf_program_header> phdr) {
    u64 base_size = 0;
    for (u16 i = 0; i < ehdr.e_phnum; i++) {
        if (phdr[i].p_memsz != 0 && (phdr[i].p_type == PT_LOAD || phdr[i].p_type == PT_SCE_RELRO)) {
            const u64 last_addr = phdr[i].p_vaddr + GetAlignedSize(phdr[i]);
            base_size = std::max(last_addr, base_size);
        }
    }
    return base_size;
}

void UnloadSelfFromMemory(MemoryManager& memory, Module& module) {
    if (module.base_virtual_addr == 0) {
        return;
    }
#ifdef ARCH_X86_64
    UnregisterPatchModule(reinterpret_cast<void*>(module.base_virtual_addr));
#endif
    static constexpr u64 TrampolineSize = 8_MB;
    if (module.wired_size != 0) {
        memory.GetBudget().ReleaseWire(module.wired_budget_ptype, module.wired_size);
        module.wired_size = 0;
        module.wired_budget_ptype = BudgetPtype::Invalid;
    }
    memory.UnmapMemory(module.base_virtual_addr, module.aligned_base_size + TrampolineSize);
    module.base_virtual_addr = 0;
}

void LoadSelfToMemory(MemoryManager& memory, Module& module, u32& max_tls_index, bool is_dynamic) {
    static constexpr size_t BlockAlign = 0x1000;
    static constexpr u64 TrampolineSize = 8_MB;

    auto& elf = module.elf;
    const auto elf_header = elf.GetElfHeader();
    const auto elf_pheader = elf.GetProgramHeader();
    const u64 base_size = CalculateSelfBaseSize(elf_header, elf_pheader);
    module.aligned_base_size = Common::AlignUp(base_size, BlockAlign);

    auto& vm_map = memory.GetVmMap();
    auto& address_space = memory.GetAddressSpace();

    const auto mod_info = ClassifySelfModule(module.file, BudgetPtype::BigApp);
    if (is_dynamic) {
        module.base_virtual_addr =
            mod_info.budget_ptype == BudgetPtype::System ? 0x800000000ULL : 0x80000000ULL;
    }
    s32 result = vm_map.MapMemory(
        &module.base_virtual_addr, module.aligned_base_size + TrampolineSize, MemoryProt::NoAccess,
        MemoryProt::NoAccess, MemoryMapFlags::Void, nullptr, 0, module.name);
    ASSERT_MSG(result == ORBIS_OK, "Failed to reserve memory for module {}", module.name);
    LOG_INFO(Core_Linker, "Loading module {} to {:#x}", module.name, module.base_virtual_addr);

#ifdef ARCH_X86_64
    VAddr trampoline_addr = module.base_virtual_addr + module.aligned_base_size;
    ASSERT(address_space.Map(trampoline_addr, TrampolineSize, -1, true) ==
           reinterpret_cast<void*>(trampoline_addr));
    RegisterPatchModule(reinterpret_cast<void*>(module.base_virtual_addr), module.aligned_base_size,
                        reinterpret_cast<void*>(trampoline_addr), TrampolineSize);
#endif

    auto object = std::make_shared<VmObject>();
    object->type = VmObjectType::Self;
    object->budget_ptype = BudgetPtype::BigApp;

    LOG_INFO(Core_Linker, "======== Load Module to Memory ========");
    LOG_INFO(Core_Linker, "base_virtual_addr ......: {:#018x}", module.base_virtual_addr);
    LOG_INFO(Core_Linker, "base_size ..............: {:#018x}", base_size);
    LOG_INFO(Core_Linker, "aligned_base_size ......: {:#018x}", module.aligned_base_size);

    const auto add_segment = [&](u16 i, bool do_map = true) {
        const elf_program_header& phdr = elf_pheader[i];
        VAddr segment_vaddr = module.base_virtual_addr + phdr.p_vaddr;
        const u64 segment_size = GetAlignedSize(phdr);
        if (do_map) {
            auto segment_prot = MemoryProt::CpuWrite;
            if ((phdr.p_flags & PF_READ) != 0) {
                segment_prot |= MemoryProt::CpuRead;
            }
            if ((phdr.p_flags & PF_WRITE) != 0) {
                segment_prot |= MemoryProt::CpuWrite;
            }
            if ((phdr.p_flags & PF_EXEC) != 0) {
                segment_prot |= MemoryProt::CpuExec;
            }

            s32 seg_res =
                vm_map.MapMemory(&segment_vaddr, segment_size, segment_prot, MemoryProt::All,
                                 MemoryMapFlags::Fixed, object, i, module.name);
            ASSERT_MSG(seg_res == ORBIS_OK, "Failed to map segment at {:#x} for module {}",
                       segment_vaddr, module.name);
            elf.LoadSegment(segment_vaddr, phdr.p_offset, phdr.p_filesz);

            if (mod_info.wire &&
                memory.GetBudget().ReserveWire(mod_info.budget_ptype, segment_size) == 0) {
                module.wired_budget_ptype = mod_info.budget_ptype;
                module.wired_size += segment_size;
            }
        }
        if (module.info.num_segments < SCE_DBG_MAX_SEGMENTS) {
            auto& segment = module.info.segments[module.info.num_segments++];
            segment.address = segment_vaddr;
            segment.prot = phdr.p_flags;
            segment.size = static_cast<u32>(segment_size);
        } else {
            LOG_ERROR(Core_Linker, "Attempting to add too many segments!");
        }
        if (phdr.p_type == PT_LOAD && module.ex_segment_count < SCE_DBG_MAX_SEGMENTS) {
            bool duplicate_ex = false;
            for (u32 s = 0; s < module.ex_segment_count; ++s) {
                if (module.ex_segments[s].address == segment_vaddr &&
                    module.ex_segments[s].size == segment_size) {
                    duplicate_ex = true;
                    break;
                }
            }
            if (!duplicate_ex) {
                auto& ex_seg = module.ex_segments[module.ex_segment_count++];
                ex_seg.address = segment_vaddr;
                ex_seg.prot = phdr.p_flags;
                ex_seg.size = static_cast<u32>(segment_size);
            }
        }
    };

#ifdef ARCH_X86_64
#if defined(_WIN32)
    const bool use_static_patching = WindowsGuestRedZoneProtection::IsStaticPatchingEnabled();
#else
    constexpr bool use_static_patching = true;
#endif
    std::vector<std::pair<VAddr, u64>> executable_segments;
    std::vector<uintptr_t> function_starts;
#endif
    for (u16 i = 0; i < elf_header.e_phnum; i++) {
        const auto header_type = elf.ElfPheaderTypeStr(elf_pheader[i].p_type);
        switch (elf_pheader[i].p_type) {
        case PT_LOAD:
        case PT_SCE_RELRO: {
            if (elf_pheader[i].p_memsz == 0) {
                LOG_ERROR(Core_Linker, "p_memsz==0 in type {}", header_type);
                continue;
            }

            const u64 segment_addr = elf_pheader[i].p_vaddr + module.base_virtual_addr;
            const u64 segment_file_size = elf_pheader[i].p_filesz;
            const u64 segment_memory_size = GetAlignedSize(elf_pheader[i]);
            const auto segment_mode = elf.ElfPheaderFlagsStr(elf_pheader[i].p_flags);
            LOG_INFO(Core_Linker, "program header = [{}] type = {}", i, header_type);
            LOG_INFO(Core_Linker, "segment_addr ..........: {:#018x}", segment_addr);
            LOG_INFO(Core_Linker, "segment_file_size .....: {:#018x}", segment_file_size);
            LOG_INFO(Core_Linker, "segment_memory_size ...: {:#018x}", segment_memory_size);
            LOG_INFO(Core_Linker, "segment_mode ..........: {}", segment_mode);

            add_segment(i);
#ifdef ARCH_X86_64
            if (elf_pheader[i].p_flags & PF_EXEC) {
                PrePatchInstructions(segment_addr, segment_file_size);
                executable_segments.emplace_back(segment_addr, segment_file_size);
            }
#endif
            break;
        }
        case PT_DYNAMIC:
            if (elf_pheader[i].p_filesz != 0) {
                module.m_dynamic.resize(elf_pheader[i].p_filesz);
                const VAddr segment_addr = std::bit_cast<VAddr>(module.m_dynamic.data());
                elf.LoadSegment(segment_addr, elf_pheader[i].p_offset, elf_pheader[i].p_filesz);
            } else {
                LOG_ERROR(Core_Linker, "p_filesz==0 in type {}", header_type);
            }
            break;
        case PT_SCE_DYNLIBDATA:
            if (elf_pheader[i].p_filesz != 0) {
                module.m_dynamic_data.resize(elf_pheader[i].p_filesz);
                const VAddr segment_addr = std::bit_cast<VAddr>(module.m_dynamic_data.data());
                elf.LoadSegment(segment_addr, elf_pheader[i].p_offset, elf_pheader[i].p_filesz);
            } else {
                LOG_ERROR(Core_Linker, "p_filesz==0 in type {}", header_type);
            }
            break;
        case PT_TLS:
            module.tls.init_image_size = elf_pheader[i].p_filesz;
            module.tls.align = elf_pheader[i].p_align;
            module.tls.image_virtual_addr = elf_pheader[i].p_vaddr + module.base_virtual_addr;
            module.tls.image_size = GetAlignedSize(elf_pheader[i]);
            module.tls.modid = ++max_tls_index;
            LOG_INFO(Core_Linker, "TLS virtual address = {:#x}", module.tls.image_virtual_addr);
            LOG_INFO(Core_Linker, "TLS image size      = {}", module.tls.image_size);
            break;
        case PT_SCE_PROCPARAM:
            module.proc_param_virtual_addr = elf_pheader[i].p_vaddr + module.base_virtual_addr;
            break;
        case PT_SCE_MODULE_PARAM:
            module.module_param_virtual_addr = elf_pheader[i].p_vaddr + module.base_virtual_addr;
            break;
        case PT_INTERP: {
            if (elf_pheader[i].p_filesz != 0) {
                module.interpreter_path.resize(elf_pheader[i].p_filesz);
                if (!elf.TryLoadSegment(std::bit_cast<VAddr>(module.interpreter_path.data()),
                                        elf_pheader[i].p_offset, elf_pheader[i].p_filesz)) {
                    LOG_WARNING(Core_Linker, "Unable to read {} segment of module {}", header_type,
                                module.name);
                    module.interpreter_path.clear();
                    break;
                }
                while (!module.interpreter_path.empty() && module.interpreter_path.back() == '\0') {
                    module.interpreter_path.pop_back();
                }
                LOG_INFO(Core_Linker, "Module interpreter: '{}'", module.interpreter_path);
            }
            break;
        }
        case PT_SCE_COMMENT: {
            if (elf_pheader[i].p_filesz != 0) {
                module.comment.resize(elf_pheader[i].p_filesz);
                if (!elf.TryLoadSegment(std::bit_cast<VAddr>(module.comment.data()),
                                        elf_pheader[i].p_offset, elf_pheader[i].p_filesz)) {
                    LOG_WARNING(Core_Linker, "Unable to read {} segment of module {}", header_type,
                                module.name);
                    module.comment.clear();
                    break;
                }
                if (module.comment.starts_with("PATH") && module.comment.size() > 12) {
                    module.comment = module.comment.substr(12);
                    module.comment = module.comment.substr(0, module.comment.find('\0'));
                } else {
                    for (char& c : module.comment) {
                        if (c == '\0') {
                            c = ' ';
                        }
                    }
                    while (!module.comment.empty() &&
                           (module.comment.back() == ' ' || module.comment.back() == '\0')) {
                        module.comment.pop_back();
                    }
                }
                LOG_INFO(Core_Linker, "Module comment: '{}'", module.comment);
            }
            break;
        }
        case PT_SCE_LIBVERSION: {
            if (elf_pheader[i].p_filesz != 0) {
                std::vector<u8> libver_data(elf_pheader[i].p_filesz);
                if (!elf.TryLoadSegment(std::bit_cast<VAddr>(libver_data.data()),
                                        elf_pheader[i].p_offset, elf_pheader[i].p_filesz)) {
                    LOG_WARNING(Core_Linker, "Unable to read {} segment of module {}", header_type,
                                module.name);
                    break;
                }
                if (!libver_data.empty()) {
                    const u8 rec_len = libver_data[0];
                    if (rec_len > 4 && 1u + rec_len <= libver_data.size()) {
                        const std::string_view rec(
                            reinterpret_cast<const char*>(libver_data.data() + 1), rec_len);
                        const auto colon = rec.find(':');
                        if (colon != std::string_view::npos && colon + 5 <= rec_len) {
                            const u8* ver_bytes =
                                reinterpret_cast<const u8*>(rec.data() + colon + 1);
                            const u32 ver = (u32(ver_bytes[0]) << 24) | (u32(ver_bytes[1]) << 16) |
                                            (u32(ver_bytes[2]) << 8) | u32(ver_bytes[3]);
                            module.sdk_version = ver;
                            LOG_INFO(Core_Linker, "SCE SDK version: {:x}.{:02x} [{:#010x}]",
                                     ver_bytes[0], ver_bytes[1], ver);
                        }
                    }
                }
            }
            break;
        }
        case PT_GNU_STACK:
        case PT_GNU_RELRO:
        case PT_NOTE:
        case PT_PHDR:
            break;
        case PT_GNU_EH_FRAME: {
            module.eh_frame_hdr_addr = elf_pheader[i].p_vaddr;
            module.eh_frame_hdr_size = elf_pheader[i].p_memsz;
            const VAddr eh_hdr_start = module.base_virtual_addr + module.eh_frame_hdr_addr;
            const VAddr eh_hdr_end = eh_hdr_start + module.eh_frame_hdr_size;
            Dwarf::EHHeaderInfo hdr_info;
            if (Dwarf::DecodeEHHdr(eh_hdr_start, eh_hdr_end, hdr_info)) {
#ifdef ARCH_X86_64
                if (!Dwarf::DecodeEHHdrTable(hdr_info, eh_hdr_end, function_starts)) {
                    LOG_ERROR(Core_Linker, "Failed to decode EH frame search table for {}",
                              module.name);
                }
#endif
                module.eh_frame_addr = hdr_info.eh_frame_ptr - module.base_virtual_addr;
                if (module.eh_frame_hdr_addr > module.eh_frame_addr) {
                    module.eh_frame_size = (module.eh_frame_hdr_addr - module.eh_frame_addr);
                } else {
                    module.eh_frame_size = (module.aligned_base_size - module.eh_frame_hdr_addr);
                }
            }
            break;
        }
        default:
            LOG_ERROR(Core_Linker, "Unimplemented type {}", header_type);
        }
    }

    const VAddr entry_addr = module.base_virtual_addr + elf.GetElfEntry();
    LOG_INFO(Core_Linker, "program entry addr ..........: {:#018x}", entry_addr);

    if (MemoryPatcher::g_eboot_address == 0) {
        std::string lower_name = module.name;
        std::ranges::transform(lower_name, lower_name.begin(),
                               [](unsigned char c) { return std::tolower(c); });
        if (lower_name == "eboot.bin" || lower_name.ends_with(".elf")) {
            MemoryPatcher::g_eboot_address = module.base_virtual_addr;
            MemoryPatcher::g_eboot_image_size = base_size;
            MemoryPatcher::g_eboot_name = module.name;
            MemoryPatcher::OnGameLoaded();
        }
    }

#ifdef ARCH_X86_64
    if (use_static_patching) {
        const bool red_zone_protection = WindowsGuestRedZoneProtection::IsStaticPatchingEnabled();
        RedZonePatchResult total{};
        for (const auto& [segment_addr, segment_size] : executable_segments) {
            total +=
                red_zone_protection
                    ? PatchRedZoneMemoryInstructions(segment_addr, segment_size, function_starts)
                    : PatchCpuInstructionsStatically(segment_addr, segment_size, function_starts);
        }
        if (total.function_count == 0) {
            if (!executable_segments.empty()) {
                LOG_WARNING(Core_Linker,
                            "Static patching could not find function boundaries for {}; it was "
                            "not applied",
                            module.name);
            }
        } else if (red_zone_protection) {
            LOG_DEBUG(
                Core_Linker,
                "Windows guest red-zone static patching for {}: {} functions, {} instructions, "
                "{} red-zone functions, {}/{} memory instructions patched "
                "({} short, {} stack-dependent, {} control-flow, {} unrelocatable), "
                "{}/{} short CPU patches applied ({} unsupported), {} indirect red-zone "
                "functions",
                module.name, total.function_count, total.instruction_count,
                total.red_zone_function_count, total.patched_memory_instruction_count,
                total.memory_instruction_count, total.short_memory_instruction_count,
                total.stack_dependent_memory_instruction_count,
                total.control_flow_memory_instruction_count,
                total.unrelocatable_memory_instruction_count,
                total.patched_cpu_patch_instruction_count, total.cpu_patch_instruction_count,
                total.unsupported_cpu_patch_instruction_count,
                total.indirect_red_zone_function_count);
            if (total.stack_dependent_memory_instruction_count != 0 ||
                total.control_flow_memory_instruction_count != 0 ||
                total.unrelocatable_memory_instruction_count != 0 ||
                total.unsupported_cpu_patch_instruction_count != 0) {
                LOG_WARNING(
                    Core_Linker,
                    "Windows guest red-zone static patching for {} is partial: {} "
                    "stack-dependent, {} control-flow, and {} unrelocatable memory instructions "
                    "were not protected; {} CPU patch instructions were unsupported",
                    module.name, total.stack_dependent_memory_instruction_count,
                    total.control_flow_memory_instruction_count,
                    total.unrelocatable_memory_instruction_count,
                    total.unsupported_cpu_patch_instruction_count);
            }
        } else {
            LOG_INFO(Core_Linker,
                     "Static CPU patching for {}: {} functions, {} instructions patched in place, "
                     "{}/{} short instructions relocated ({} left to the exception handler); "
                     "outside functions: {} patched in place, {} left to the exception handler",
                     module.name, total.function_count, total.inplace_cpu_patch_instruction_count,
                     total.patched_cpu_patch_instruction_count, total.cpu_patch_instruction_count,
                     total.unsupported_cpu_patch_instruction_count,
                     total.uncovered_inplace_cpu_patch_instruction_count,
                     total.uncovered_unsupported_cpu_patch_instruction_count);
        }
    } else {
        for (const auto& [segment_addr, segment_size] : executable_segments) {
            PatchGuestRdtsc(segment_addr, segment_size, function_starts);
        }
    }
#endif
}

} // namespace Core
