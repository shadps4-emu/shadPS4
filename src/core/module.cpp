// SPDX-FileCopyrightText: Copyright 2024-2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <fmt/format.h>
#include "common/alignment.h"
#include "common/arch.h"
#include "common/assert.h"
#include "common/logging/log.h"
#include "common/memory_patcher.h"
#include "common/sha1.h"
#include "common/string_util.h"
#include "core/aerolib/aerolib.h"
#include "core/cpu_patches.h"
#include "core/libraries/error_codes.h"
#include "core/loader/dwarf.h"
#include "core/memory/kernel.h"
#include "core/module.h"
#include "core/tls.h"

namespace Core {

using EntryFunc = PS4_SYSV_ABI int (*)(size_t args, const void* argp, void* param);

static u64 GetAlignedSize(const elf_program_header& phdr) {
    return (phdr.p_align != 0 ? (phdr.p_memsz + (phdr.p_align - 1)) & ~(phdr.p_align - 1)
                              : phdr.p_memsz);
}

static u64 CalculateBaseSize(const elf_header& ehdr, std::span<const elf_program_header> phdr) {
    u64 base_size = 0;
    for (u16 i = 0; i < ehdr.e_phnum; i++) {
        if (phdr[i].p_memsz != 0 && (phdr[i].p_type == PT_LOAD || phdr[i].p_type == PT_SCE_RELRO)) {
            const u64 last_addr = phdr[i].p_vaddr + GetAlignedSize(phdr[i]);
            base_size = std::max(last_addr, base_size);
        }
    }
    return base_size;
}

static std::string EncodeId(u64 nVal) {
    std::string enc;
    static constexpr std::string_view codes =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+-";
    if (nVal < 0x40u) {
        enc += codes[nVal];
    } else {
        if (nVal < 0x1000u) {
            enc += codes[static_cast<u16>(nVal >> 6u) & 0x3fu];
            enc += codes[nVal & 0x3fu];
        } else {
            enc += codes[static_cast<u16>(nVal >> 12u) & 0x3fu];
            enc += codes[static_cast<u16>(nVal >> 6u) & 0x3fu];
            enc += codes[nVal & 0x3fu];
        }
    }
    return enc;
}

std::string Module::StringToNid(std::string_view symbol) {
    static constexpr std::array<u8, 16> Salt = {0x51, 0x8D, 0x64, 0xA6, 0x35, 0xDE, 0xD8, 0xC1,
                                                0xE6, 0xB0, 0x39, 0xB1, 0xC3, 0xE5, 0x52, 0x30};
    std::vector<u8> input(symbol.size() + Salt.size());
    std::memcpy(input.data(), symbol.data(), symbol.size());
    std::memcpy(input.data() + symbol.size(), Salt.data(), Salt.size());

    sha1::SHA1::digest8_t hash;
    sha1::SHA1 sha;
    sha.processBytes(input.data(), input.size());
    sha.getDigestBytes(hash);

    u64 digest;
    std::memcpy(&digest, hash, sizeof(digest));

    static constexpr std::string_view codes =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+-";
    std::string dst(11, '\0');

    for (int i = 0; i < 10; i++) {
        dst[i] = codes[(digest >> (58 - i * 6)) & 0x3f];
    }
    dst[10] = codes[(digest & 0xf) * 4];
    return dst;
}

struct ModuleBudgetInfo {
    BudgetPtype budget_ptype;
    VmContainer vm_container;
    bool wire;
    bool use_2mb;
    bool skip_2mb_precheck;
};

ModuleBudgetInfo ClassifyModule(std::filesystem::path path, BudgetPtype process_budget) {
    ModuleBudgetInfo info{};

    const auto filename = path.filename().string();
    const bool is_libc_or_fios = (filename == "libc.sprx" || filename == "libSceFios2.sprx");
    const bool is_system = path.string().contains("sys_modules");
    if (is_system && !is_libc_or_fios) {
        // System library.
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

Module::Module(Core::MemoryManager* memory_, const std::filesystem::path& file_,
               std::unique_ptr<Core::FileSys::IFile> handle, u32& max_tls_index, s32 id_,
               bool is_dynamic)
    : id{id_}, memory{memory_}, file{file_}, name{file.filename().string()} {
    const size_t copy_len = std::min(name.size(), info.name.size() - 1);
    std::memcpy(info.name.data(), name.data(), copy_len);
    elf.Open(std::move(handle));
    if (elf.IsElfFile()) {
        LoadModuleToMemory(max_tls_index, is_dynamic);
        LoadDynamicInfo();
        LoadSymbols();
    }
}

Module::~Module() {
    UnloadFromMemory();
}

s32 Module::Start(u64 args, const void* argp, void* param) {
    LOG_INFO(Core_Linker, "Module started : {}", name);
    const VAddr base = GetBaseAddress();
    s32 res = ORBIS_OK;
    if (dynamic_info.has_init) {
        const VAddr addr = base + dynamic_info.init_virtual_addr;
        res = reinterpret_cast<EntryFunc>(addr)(args, argp, param);
    } else if (void* mod_start = FindByNid("BaOKcng8g88")) {
        res = reinterpret_cast<EntryFunc>(mod_start)(args, argp, param);
    }
    is_started = true;
    return res;
}

s32 Module::Stop(u64 args, const void* argp, void* param) {
    if (!is_started) {
        return ORBIS_OK;
    }
    s32 res = ORBIS_OK;
    const VAddr base = GetBaseAddress();
    if (dynamic_info.has_fini) {
        const VAddr addr = base + dynamic_info.fini_virtual_addr;
        res = reinterpret_cast<EntryFunc>(addr)(args, argp, param);
    } else if (void* mod_stop = FindByNid("KpDMrPHvt3Q")) {
        res = reinterpret_cast<EntryFunc>(mod_stop)(args, argp, param);
    }
    is_started = false;
    return res;
}

void Module::UnloadFromMemory() {
    if (base_virtual_addr == 0) {
        return;
    }
#ifdef ARCH_X86_64
    UnregisterPatchModule(reinterpret_cast<void*>(base_virtual_addr));
#endif
    static constexpr u64 TrampolineSize = 8_MB;
    if (memory != nullptr) {
        if (wired_size != 0) {
            memory->GetBudget().ReleaseWire(wired_budget_ptype, wired_size);
            wired_size = 0;
            wired_budget_ptype = BudgetPtype::Invalid;
        }
        memory->UnmapMemory(base_virtual_addr, aligned_base_size + TrampolineSize);
    }
    base_virtual_addr = 0;
}

void Module::LoadModuleToMemory(u32& max_tls_index, bool is_dynamic) {
    static constexpr size_t BlockAlign = 0x1000;
    static constexpr u64 TrampolineSize = 8_MB;

    // Retrieve elf header and program header
    const auto elf_header = elf.GetElfHeader();
    const auto elf_pheader = elf.GetProgramHeader();
    const u64 base_size = CalculateBaseSize(elf_header, elf_pheader);
    aligned_base_size = Common::AlignUp(base_size, BlockAlign);

    auto& vm_map = memory->GetVmMap();
    auto& address_space = memory->GetAddressSpace();

    // Reserve memory area for module
    const auto mod_info = ClassifyModule(file, BudgetPtype::BigApp);
    if (is_dynamic) {
        base_virtual_addr =
            mod_info.budget_ptype == BudgetPtype::System ? 0x800000000ULL : 0x80000000ULL;
    }
    s32 result = vm_map.MapMemory(&base_virtual_addr, aligned_base_size + TrampolineSize,
                                  MemoryProt::NoAccess, MemoryProt::NoAccess, MemoryMapFlags::Void,
                                  nullptr, 0, name);
    ASSERT_MSG(result == ORBIS_OK, "Failed to reserve memory for module {}", name);
    LOG_INFO(Core_Linker, "Loading module {} to {:#x}", name, base_virtual_addr);

#ifdef ARCH_X86_64
    // Initialize trampoline generator.
    VAddr trampoline_addr = base_virtual_addr + aligned_base_size;
    ASSERT(address_space.Map(trampoline_addr, TrampolineSize, -1, true) ==
           reinterpret_cast<void*>(trampoline_addr));
    RegisterPatchModule(reinterpret_cast<void*>(base_virtual_addr), aligned_base_size,
                        reinterpret_cast<void*>(trampoline_addr), TrampolineSize);
#endif

    // Create SELF vm object
    auto object = std::make_shared<VmObject>();
    object->type = VmObjectType::Self;
    object->budget_ptype = BudgetPtype::BigApp;

    LOG_INFO(Core_Linker, "======== Load Module to Memory ========");
    LOG_INFO(Core_Linker, "base_virtual_addr ......: {:#018x}", base_virtual_addr);
    LOG_INFO(Core_Linker, "base_size ..............: {:#018x}", base_size);
    LOG_INFO(Core_Linker, "aligned_base_size ......: {:#018x}", aligned_base_size);

    const auto add_segment = [&](u16 i, bool do_map = true) {
        const elf_program_header& phdr = elf_pheader[i];
        VAddr segment_vaddr = base_virtual_addr + phdr.p_vaddr;
        const u64 segment_size = GetAlignedSize(phdr);
        if (do_map) {
            // Convert ELF flags to memory prot.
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

            // Map module segments
            s32 result = vm_map.MapMemory(&segment_vaddr, segment_size, segment_prot,
                                          MemoryProt::All, MemoryMapFlags::Fixed, object, i, name);
            ASSERT_MSG(result == ORBIS_OK, "Failed to map segment at {:#x} for module {}",
                       segment_vaddr, name);
            elf.LoadSegment(segment_vaddr, phdr.p_offset, phdr.p_filesz);

            if (mod_info.wire &&
                memory->GetBudget().ReserveWire(mod_info.budget_ptype, segment_size) == 0) {
                wired_budget_ptype = mod_info.budget_ptype;
                wired_size += segment_size;
            }
        }
        if (info.num_segments < SCE_DBG_MAX_SEGMENTS) {
            auto& segment = info.segments[info.num_segments++];
            segment.address = segment_vaddr;
            segment.prot = phdr.p_flags;
            segment.size = static_cast<u32>(segment_size);
        } else {
            LOG_ERROR(Core_Linker, "Attempting to add too many segments!");
        }
        if (phdr.p_type == PT_LOAD && ex_segment_count < SCE_DBG_MAX_SEGMENTS) {
            bool duplicate_ex = false;
            for (u32 s = 0; s < ex_segment_count; ++s) {
                if (ex_segments[s].address == segment_vaddr &&
                    ex_segments[s].size == segment_size) {
                    duplicate_ex = true;
                    break;
                }
            }
            if (!duplicate_ex) {
                auto& ex_seg = ex_segments[ex_segment_count++];
                ex_seg.address = segment_vaddr;
                ex_seg.prot = phdr.p_flags;
                ex_seg.size = static_cast<u32>(segment_size);
            }
        }
    };

#ifdef ARCH_X86_64
    // Static patching rewrites the functions of the executable segments ahead of time. Initially
    // useful because Windows uses it for guest red-zone protection, and macOS to apply its CPU
    // patches, but now used on all OSes to patch 4-byte instructions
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

            const u64 segment_addr = elf_pheader[i].p_vaddr + base_virtual_addr;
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
                m_dynamic.resize(elf_pheader[i].p_filesz);
                const VAddr segment_addr = std::bit_cast<VAddr>(m_dynamic.data());
                elf.LoadSegment(segment_addr, elf_pheader[i].p_offset, elf_pheader[i].p_filesz);
            } else {
                LOG_ERROR(Core_Linker, "p_filesz==0 in type {}", header_type);
            }
            break;
        case PT_SCE_DYNLIBDATA:
            if (elf_pheader[i].p_filesz != 0) {
                m_dynamic_data.resize(elf_pheader[i].p_filesz);
                const VAddr segment_addr = std::bit_cast<VAddr>(m_dynamic_data.data());
                elf.LoadSegment(segment_addr, elf_pheader[i].p_offset, elf_pheader[i].p_filesz);
            } else {
                LOG_ERROR(Core_Linker, "p_filesz==0 in type {}", header_type);
            }
            break;
        case PT_TLS:
            tls.init_image_size = elf_pheader[i].p_filesz;
            tls.align = elf_pheader[i].p_align;
            tls.image_virtual_addr = elf_pheader[i].p_vaddr + base_virtual_addr;
            tls.image_size = GetAlignedSize(elf_pheader[i]);
            tls.modid = ++max_tls_index;
            LOG_INFO(Core_Linker, "TLS virtual address = {:#x}", tls.image_virtual_addr);
            LOG_INFO(Core_Linker, "TLS image size      = {}", tls.image_size);
            break;
        case PT_SCE_PROCPARAM:
            proc_param_virtual_addr = elf_pheader[i].p_vaddr + base_virtual_addr;
            break;
        case PT_SCE_MODULE_PARAM:
            module_param_virtual_addr = elf_pheader[i].p_vaddr + base_virtual_addr;
            break;
        case PT_INTERP: {
            if (elf_pheader[i].p_filesz != 0) {
                interpreter_path.resize(elf_pheader[i].p_filesz);
                if (!elf.TryLoadSegment(std::bit_cast<VAddr>(interpreter_path.data()),
                                        elf_pheader[i].p_offset, elf_pheader[i].p_filesz)) {
                    LOG_WARNING(Core_Linker, "Unable to read {} segment of module {}", header_type,
                                name);
                    interpreter_path.clear();
                    break;
                }
                while (!interpreter_path.empty() && interpreter_path.back() == '\0') {
                    interpreter_path.pop_back();
                }
                LOG_INFO(Core_Linker, "Module interpreter: '{}'", interpreter_path);
            }
            break;
        }
        case PT_SCE_COMMENT: {
            if (elf_pheader[i].p_filesz != 0) {
                comment.resize(elf_pheader[i].p_filesz);
                if (!elf.TryLoadSegment(std::bit_cast<VAddr>(comment.data()),
                                        elf_pheader[i].p_offset, elf_pheader[i].p_filesz)) {
                    LOG_WARNING(Core_Linker, "Unable to read {} segment of module {}", header_type,
                                name);
                    comment.clear();
                    break;
                }
                if (comment.starts_with("PATH") && comment.size() > 12) {
                    comment = comment.substr(12);
                    comment = comment.substr(0, comment.find('\0'));
                } else {
                    for (char& c : comment) {
                        if (c == '\0') {
                            c = ' ';
                        }
                    }
                    while (!comment.empty() && (comment.back() == ' ' || comment.back() == '\0')) {
                        comment.pop_back();
                    }
                }
                LOG_INFO(Core_Linker, "Module comment: '{}'", comment);
            }
            break;
        }
        case PT_SCE_LIBVERSION: {
            if (elf_pheader[i].p_filesz != 0) {
                std::vector<u8> libver_data(elf_pheader[i].p_filesz);
                if (!elf.TryLoadSegment(std::bit_cast<VAddr>(libver_data.data()),
                                        elf_pheader[i].p_offset, elf_pheader[i].p_filesz)) {
                    LOG_WARNING(Core_Linker, "Unable to read {} segment of module {}", header_type,
                                name);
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
                            sdk_version = ver;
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
            // Non-loadable metadata/flags segments; nothing to map
            break;
        case PT_GNU_EH_FRAME: {
            eh_frame_hdr_addr = elf_pheader[i].p_vaddr;
            eh_frame_hdr_size = elf_pheader[i].p_memsz;
            const VAddr eh_hdr_start = base_virtual_addr + eh_frame_hdr_addr;
            const VAddr eh_hdr_end = eh_hdr_start + eh_frame_hdr_size;
            Dwarf::EHHeaderInfo hdr_info;
            if (Dwarf::DecodeEHHdr(eh_hdr_start, eh_hdr_end, hdr_info)) {
#ifdef ARCH_X86_64
                if (!Dwarf::DecodeEHHdrTable(hdr_info, eh_hdr_end, function_starts)) {
                    LOG_ERROR(Core_Linker, "Failed to decode EH frame search table for {}", name);
                }
#endif
                eh_frame_addr = hdr_info.eh_frame_ptr - base_virtual_addr;
                if (eh_frame_hdr_addr > eh_frame_addr) {
                    eh_frame_size = (eh_frame_hdr_addr - eh_frame_addr);
                } else {
                    eh_frame_size = (aligned_base_size - eh_frame_hdr_addr);
                }
            }
            break;
        }
        default:
            LOG_ERROR(Core_Linker, "Unimplemented type {}", header_type);
        }
    }

    const VAddr entry_addr = base_virtual_addr + elf.GetElfEntry();
    LOG_INFO(Core_Linker, "program entry addr ..........: {:#018x}", entry_addr);

    if (MemoryPatcher::g_eboot_address == 0) {
        // TODO: Come up with a more reliable way to detect the main executable.
        std::string lower_name = name;
        std::ranges::transform(lower_name, lower_name.begin(),
                               [](unsigned char c) { return std::tolower(c); });
        if (lower_name == "eboot.bin" || lower_name.ends_with(".elf")) {
            MemoryPatcher::g_eboot_address = base_virtual_addr;
            MemoryPatcher::g_eboot_image_size = base_size;
            MemoryPatcher::g_eboot_name = name;
            MemoryPatcher::OnGameLoaded();
        }
    }

#ifdef ARCH_X86_64
    // The game's memory patches are applied first, so that the code decoded here is the code
    // that executes.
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
                            name);
            }
        } else if (red_zone_protection) {
            LOG_DEBUG(
                Core_Linker,
                "Windows guest red-zone static patching for {}: {} functions, {} instructions, "
                "{} red-zone functions, {}/{} memory instructions patched "
                "({} short, {} stack-dependent, {} control-flow, {} unrelocatable), "
                "{}/{} short CPU patches applied ({} unsupported), {} indirect red-zone "
                "functions",
                name, total.function_count, total.instruction_count, total.red_zone_function_count,
                total.patched_memory_instruction_count, total.memory_instruction_count,
                total.short_memory_instruction_count,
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
                    name, total.stack_dependent_memory_instruction_count,
                    total.control_flow_memory_instruction_count,
                    total.unrelocatable_memory_instruction_count,
                    total.unsupported_cpu_patch_instruction_count);
            }
        } else {
            LOG_INFO(Core_Linker,
                     "Static CPU patching for {}: {} functions, {} instructions patched in place, "
                     "{}/{} short instructions relocated ({} left to the exception handler); "
                     "outside functions: {} patched in place, {} left to the exception handler",
                     name, total.function_count, total.inplace_cpu_patch_instruction_count,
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

void Module::LoadDynamicInfo() {
    if (m_dynamic.empty()) {
        return;
    }
    const u64 dyn_data_size = m_dynamic_data.size();
    const auto dynlib_ptr = [&](u64 offset, u64 size = 1) -> u8* {
        if (offset > dyn_data_size || size > dyn_data_size - offset) {
            return nullptr;
        }
        return m_dynamic_data.data() + offset;
    };
    const auto* dyn_end = reinterpret_cast<const elf_dynamic*>(m_dynamic.data() + m_dynamic.size());
    for (const auto* dyn = reinterpret_cast<const elf_dynamic*>(m_dynamic.data());
         dyn < dyn_end && dyn->d_tag != DT_NULL; dyn++) {
        switch (dyn->d_tag) {
        case DT_SCE_HASH: // Offset of the hash table.
            dynamic_info.hash_table = dynlib_ptr(dyn->d_un.d_ptr);
            break;
        case DT_SCE_HASHSZ: // Size of the hash table
            dynamic_info.hash_table_size = dyn->d_un.d_val;
            break;
        case DT_SCE_STRTAB: // Offset of the string table.
            dynamic_info.str_table = reinterpret_cast<char*>(dynlib_ptr(dyn->d_un.d_ptr));
            break;
        case DT_SCE_STRSZ: // Size of the string table.
            dynamic_info.str_table_size = dyn->d_un.d_val;
            break;
        case DT_SCE_SYMTAB: // Offset of the symbol table.
            dynamic_info.symbol_table = reinterpret_cast<elf_symbol*>(dynlib_ptr(dyn->d_un.d_ptr));
            break;
        case DT_SCE_SYMTABSZ: // Size of the symbol table.
            dynamic_info.symbol_table_total_size = dyn->d_un.d_val;
            break;
        case DT_INIT:
            dynamic_info.init_virtual_addr = dyn->d_un.d_ptr;
            dynamic_info.has_init = true;
            break;
        case DT_FINI:
            dynamic_info.fini_virtual_addr = dyn->d_un.d_ptr;
            dynamic_info.has_fini = true;
            break;
        case DT_SCE_PLTGOT: // Offset of the global offset table.
            dynamic_info.pltgot_virtual_addr = dyn->d_un.d_ptr;
            break;
        case DT_SCE_JMPREL: // Offset of the table containing jump slots.
            dynamic_info.jmp_relocation_table =
                reinterpret_cast<elf_relocation*>(dynlib_ptr(dyn->d_un.d_ptr));
            break;
        case DT_SCE_PLTRELSZ: // Size of the global offset table.
            dynamic_info.jmp_relocation_table_size = dyn->d_un.d_val;
            break;
        case DT_SCE_PLTREL: // The type of relocations in the relocation table. Should be DT_RELA
            dynamic_info.jmp_relocation_type = dyn->d_un.d_val;
            if (dynamic_info.jmp_relocation_type != DT_RELA) {
                LOG_WARNING(Core_Linker, "DT_SCE_PLTREL is NOT DT_RELA should check!");
            }
            break;
        case DT_SCE_RELA: // Offset of the relocation table.
            dynamic_info.relocation_table =
                reinterpret_cast<elf_relocation*>(dynlib_ptr(dyn->d_un.d_ptr));
            break;
        case DT_SCE_RELASZ: // Size of the relocation table.
            dynamic_info.relocation_table_size = dyn->d_un.d_val;
            break;
        case DT_SCE_RELAENT: // The size of relocation table entries.
            dynamic_info.relocation_table_entries_size = dyn->d_un.d_val;
            if (dynamic_info.relocation_table_entries_size != 0x18) {
                LOG_WARNING(Core_Linker, "DT_SCE_RELAENT is NOT 0x18 should check!");
            }
            break;
        case DT_INIT_ARRAY: // Address of the array of pointers to initialization functions
            dynamic_info.init_array_virtual_addr = dyn->d_un.d_ptr;
            break;
        case DT_FINI_ARRAY: // Address of the array of pointers to termination functions
            dynamic_info.fini_array_virtual_addr = dyn->d_un.d_ptr;
            break;
        case DT_INIT_ARRAYSZ: // Size in bytes of the array of initialization functions
            dynamic_info.init_array_size = dyn->d_un.d_val;
            break;
        case DT_FINI_ARRAYSZ: // Size in bytes of the array of terminationfunctions
            dynamic_info.fini_array_size = dyn->d_un.d_val;
            break;
        case DT_PREINIT_ARRAY: // Address of the array of pointers to pre - initialization functions
            dynamic_info.preinit_array_virtual_addr = dyn->d_un.d_ptr;
            break;
        case DT_PREINIT_ARRAYSZ: // Size in bytes of the array of pre - initialization functions
            dynamic_info.preinit_array_size = dyn->d_un.d_val;
            break;
        case DT_SCE_SYMENT: // The size of symbol table entries
            dynamic_info.symbol_table_entries_size = dyn->d_un.d_val;
            if (dynamic_info.symbol_table_entries_size != 0x18) {
                LOG_WARNING(Core_Linker, "DT_SCE_SYMENT is NOT 0x18 should check!");
            }
            break;
        case DT_DEBUG:
            dynamic_info.debug = dyn->d_un.d_val;
            break;
        case DT_TEXTREL:
            dynamic_info.textrel = dyn->d_un.d_val;
            break;
        case DT_FLAGS:
            dynamic_info.flags = dyn->d_un.d_val;
            // This value should always be DF_TEXTREL (0x04)
            if (dynamic_info.flags != 0x04) {
                LOG_WARNING(Core_Linker, "DT_FLAGS is NOT 0x04 should check!");
            }
            break;
        case DT_NEEDED:
            // Offset of the library string in the string table to be linked in.
            // In theory this should already be filled from about just make a test case
            if (dynamic_info.str_table) {
                dynamic_info.needed.push_back(dynamic_info.str_table + dyn->d_un.d_val);
            } else {
                LOG_ERROR(Core_Linker, "DT_NEEDED str table is not loaded should check!");
            }
            break;
        case DT_SCE_NEEDED_MODULE: {
            ModuleInfo& mod_info = dynamic_info.import_modules.emplace_back();
            mod_info.value = dyn->d_un.d_val;
            if (dynamic_info.str_table && mod_info.name_offset < dynamic_info.str_table_size) {
                mod_info.name = dynamic_info.str_table + mod_info.name_offset;
            }
            mod_info.enc_id = EncodeId(mod_info.id);
            break;
        }
        case DT_SCE_IMPORT_LIB: {
            LibraryInfo& lib_info = dynamic_info.import_libs.emplace_back();
            lib_info.value = dyn->d_un.d_val;
            if (dynamic_info.str_table && lib_info.name_offset < dynamic_info.str_table_size) {
                lib_info.name = dynamic_info.str_table + lib_info.name_offset;
            }
            lib_info.enc_id = EncodeId(lib_info.id);
            break;
        }
        case DT_SCE_FINGERPRINT:
            LOG_INFO(Core_Linker, "DT_SCE_FINGERPRINT offset = {:#018x}", dyn->d_un.d_val);
            if (const u8* fp = dynlib_ptr(dyn->d_un.d_val, SCE_DBG_NUM_FINGERPRINT)) {
                std::memcpy(info.fingerprint.data(), fp, SCE_DBG_NUM_FINGERPRINT);
            }
            break;
        case DT_SCE_IMPORT_LIB_ATTR:
            // Upper 32 bits: module index * 0x10000; lower 32 bits: attribute flags (0x9).
            LOG_TRACE(Core_Linker, "DT_SCE_IMPORT_LIB_ATTR value = {:#018x}", dyn->d_un.d_val);
            break;
        case DT_SCE_ORIGINAL_FILENAME:
            if (dynamic_info.str_table && dyn->d_un.d_val < dynamic_info.str_table_size) {
                dynamic_info.filename = dynamic_info.str_table + dyn->d_un.d_val;
            }
            break;
        case DT_SCE_MODULE_INFO: {
            ModuleInfo& mod_info = dynamic_info.export_modules.emplace_back();
            mod_info.value = dyn->d_un.d_val;
            if (dynamic_info.str_table && mod_info.name_offset < dynamic_info.str_table_size) {
                mod_info.name = dynamic_info.str_table + mod_info.name_offset;
            }
            mod_info.enc_id = EncodeId(mod_info.id);
            if (info.name[0] == '\0' && IsSharedLib() && !mod_info.name.empty()) {
                const std::string full_name = mod_info.name + ".sprx";
                const size_t n = std::min(full_name.size(), info.name.size() - 1);
                std::memcpy(info.name.data(), full_name.data(), n);
                info.name[n] = '\0';
            }
            break;
        }
        case DT_SCE_MODULE_ATTR:
            LOG_TRACE(Core_Linker, "DT_SCE_MODULE_ATTR value = {:#018x}", dyn->d_un.d_val);
            break;
        case DT_SCE_EXPORT_LIB: {
            LibraryInfo& lib_info = dynamic_info.export_libs.emplace_back();
            lib_info.value = dyn->d_un.d_val;
            if (dynamic_info.str_table && lib_info.name_offset < dynamic_info.str_table_size) {
                lib_info.name = dynamic_info.str_table + lib_info.name_offset;
            }
            lib_info.enc_id = EncodeId(lib_info.id);
            break;
        }
        default:
            LOG_INFO(Core_Linker, "unsupported dynamic tag ..........: {:#018x}", dyn->d_tag);
        }
    }
    if (dynamic_info.str_table_size > 0 && !dynamic_info.str_table) {
        dynamic_info.str_table_size = 0;
    }
    if (!dynlib_ptr(0, dynamic_info.relocation_table_size)) {
        dynamic_info.relocation_table_size = 0;
    }
    if (!dynlib_ptr(0, dynamic_info.jmp_relocation_table_size)) {
        dynamic_info.jmp_relocation_table_size = 0;
    }
    const u32 relabits_num =
        static_cast<u32>(dynamic_info.relocation_table_size / sizeof(elf_relocation) +
                         dynamic_info.jmp_relocation_table_size / sizeof(elf_relocation));
    rela_bits.resize((relabits_num + 7) / 8);
}

void Module::LoadSymbols() {
    const auto symbol_database = [this](Loader::SymbolsResolver& symbol, bool export_func) {
        if (!dynamic_info.symbol_table || !dynamic_info.str_table ||
            dynamic_info.symbol_table_total_size == 0) {
            LOG_INFO(Core_Linker, "Symbol table not found!");
            return;
        }
        for (auto* sym = dynamic_info.symbol_table;
             reinterpret_cast<u8*>(sym) < reinterpret_cast<u8*>(dynamic_info.symbol_table) +
                                              dynamic_info.symbol_table_total_size;
             sym++) {
            if (sym->st_name >= dynamic_info.str_table_size) {
                continue;
            }
            const u8 bind = sym->GetBind();
            const u8 type = sym->GetType();
            const u8 visibility = sym->GetVisibility();
            const auto id = std::string(dynamic_info.str_table + sym->st_name);
            const auto ids = Common::SplitString(id, '#');
            if (ids.size() != 3) {
                continue;
            }

            const auto* library = FindLibrary(ids[1]);
            const auto* module = FindModule(ids[2]);
            ASSERT_MSG(library && module, "Unable to find library and module");
            if ((bind != STB_GLOBAL && bind != STB_WEAK) ||
                (type != STT_FUN && type != STT_OBJECT && type != STT_TLS && type != STT_NOTYPE) ||
                export_func != (sym->st_value != 0 || sym->st_shndx != 0)) {
                continue;
            }
            if (export_func && (visibility == STV_HIDDEN || visibility == STV_INTERNAL)) {
                continue;
            }

            const auto aeronid = AeroLib::FindByNid(ids.at(0).c_str());
            const auto nid_name = aeronid ? aeronid->name : "UNK";

            Loader::SymbolResolver sym_r{};
            sym_r.name = ids.at(0);
            sym_r.nidName = nid_name;
            sym_r.library = library->name;
            sym_r.library_version = library->version;
            sym_r.module = module->name;
            switch (type) {
            case STT_NOTYPE:
                sym_r.type = Loader::SymbolType::NoType;
                break;
            case STT_FUN:
                sym_r.type = Loader::SymbolType::Function;
                break;
            case STT_OBJECT:
                sym_r.type = Loader::SymbolType::Object;
                break;
            case STT_TLS:
                sym_r.type = Loader::SymbolType::Tls;
                break;
            default:
                sym_r.type = Loader::SymbolType::Unknown;
                break;
            }
            const VAddr sym_addr =
                export_func ? (type == STT_TLS ? sym->st_value : sym->st_value + base_virtual_addr)
                            : 0;
            symbol.AddSymbol(sym_r, sym_addr, bind == STB_WEAK);
        }
    };
    symbol_database(export_sym, true);
    symbol_database(import_sym, false);
}

bool Module::ContainsSegmentAddress(VAddr addr, u32 flags) const {
    if (flags == 1) {
        return ex_segment_count > 0 && addr >= ex_segments[0].address &&
               addr < ex_segments[0].address + ex_segments[0].size;
    }
    if (flags == 2) {
        for (u32 i = 1; i < ex_segment_count; ++i) {
            if (addr >= ex_segments[i].address &&
                addr < ex_segments[i].address + ex_segments[i].size) {
                return true;
            }
        }
        return false;
    }
    return false;
}

OrbisKernelModuleInfoEx Module::GetModuleInfoEx() const {
    return OrbisKernelModuleInfoEx{
        .name = info.name,
        .id = id,
        .tls_index = tls.modid,
        .tls_init_addr = tls.image_virtual_addr,
        .tls_init_size = tls.init_image_size,
        .tls_size = tls.image_size,
        .tls_offset = tls.offset,
        .tls_align = tls.align,
        .init_proc_addr =
            dynamic_info.has_init ? base_virtual_addr + dynamic_info.init_virtual_addr : 0,
        .fini_proc_addr =
            dynamic_info.has_fini ? base_virtual_addr + dynamic_info.fini_virtual_addr : 0,
        .eh_frame_hdr_addr = base_virtual_addr + eh_frame_hdr_addr,
        .eh_frame_addr = base_virtual_addr + eh_frame_addr,
        .eh_frame_hdr_size = eh_frame_hdr_size,
        .eh_frame_size = eh_frame_size,
        .segments = ex_segments,
        .segment_count = ex_segment_count,
        .ref_count = ref_count,
    };
}

const ModuleInfo* Module::FindModule(std::string_view id) {
    const auto& import_modules = dynamic_info.import_modules;
    for (u32 i = 0; const auto& mod : import_modules) {
        if (mod.enc_id == id) {
            return &import_modules[i];
        }
        i++;
    }
    const auto& export_modules = dynamic_info.export_modules;
    for (u32 i = 0; const auto& mod : export_modules) {
        if (mod.enc_id == id) {
            return &export_modules[i];
        }
        i++;
    }
    return id.empty() ? &export_modules[0] : nullptr;
}

const LibraryInfo* Module::FindLibrary(std::string_view id) {
    const auto& import_libs = dynamic_info.import_libs;
    for (u32 i = 0; const auto& lib : import_libs) {
        if (lib.enc_id == id) {
            return &import_libs[i];
        }
        i++;
    }
    const auto& export_libs = dynamic_info.export_libs;
    for (u32 i = 0; const auto& lib : export_libs) {
        if (lib.enc_id == id) {
            return &export_libs[i];
        }
        i++;
    }
    return id.empty() ? &export_libs[0] : nullptr;
}

void* Module::FindByName(std::string_view name) {
    const auto nid_str = StringToNid(name);
    const auto symbols = export_sym.GetSymbols();
    const auto it = std::ranges::find_if(symbols, [&](const Loader::SymbolRecord& record) {
        return record.symbol.name == nid_str ||
               (record.symbol.nidName != "UNK" && record.symbol.nidName == name);
    });
    if (it != symbols.end()) {
        return reinterpret_cast<void*>(it->virtual_address);
    }
    return nullptr;
}

void* Module::FindByNid(std::string_view nid) {
    const auto symbols = export_sym.GetSymbols();
    const auto it = std::ranges::find_if(
        symbols, [&](const Loader::SymbolRecord& record) { return record.symbol.name == nid; });
    if (it != symbols.end()) {
        return reinterpret_cast<void*>(it->virtual_address);
    }
    return nullptr;
}

} // namespace Core
