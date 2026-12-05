// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <bit>
#include <cctype>
#include <vector>
#include <fmt/format.h>
#include "common/alignment.h"
#include "common/arch.h"
#include "common/assert.h"
#include "common/elf_info.h"
#include "common/logging/formatter.h"
#include "common/logging/log.h"
#include "common/memory_patcher.h"
#include "common/path_util.h"
#include "common/thread.h"
#include "core/cpu_patches.h"
#include "core/file_sys/backends/host_fs.h"
#include "core/file_sys/fs.h"
#include "core/ipc/ipc.h"
#include "core/libraries/kernel/kernel.h"
#include "core/libraries/kernel/memory.h"
#include "core/libraries/kernel/orbis_error.h"
#include "core/libraries/kernel/process.h"
#include "core/libraries/libc_internal/libc_internal.h"
#include "core/libraries/sysmodule/sysmodule.h"
#include "core/loader/dwarf.h"
#include "core/memory/dynlib.h"
#include "core/memory/kernel.h"
#include "core/memory/self.h"

#ifndef _WIN32
#include <signal.h>
#endif

namespace Core {

static u64 GetAlignedSize(const elf_program_header& phdr) {
    const u64 align =
        phdr.p_align != 0 ? std::max<u64>(phdr.p_align, GUEST_PAGE_SIZE) : GUEST_PAGE_SIZE;
    return Common::AlignUp(phdr.p_memsz, align);
}

struct ImageParams {
    u64 min_addr{~0ull};
    u64 max_addr{};
    const elf_program_header* text{};
    const elf_program_header* data{};
    const elf_program_header* relro{};
    const elf_program_header* dynamic{};
    const elf_program_header* dynlib_data{};
};

static s32 ScanPhdr(ImageParams& imgp, std::span<const elf_program_header> headers) {
    static constexpr u64 BlockAlign = 0x1000;
    for (const auto& phdr : headers) {
        switch (phdr.p_type) {
        case PT_LOAD:
        case PT_SCE_RELRO:
        case PT_DYNAMIC:
        case PT_TLS:
        case PT_GNU_EH_FRAME:
            if (phdr.p_filesz > phdr.p_memsz || phdr.p_memsz > 0x7fffffff ||
                phdr.p_offset > 0xffffffff) {
                return ORBIS_KERNEL_ERROR_ENOEXEC;
            }
            break;
        case PT_SCE_DYNLIBDATA:
        case PT_SCE_COMMENT:
            if (phdr.p_memsz != 0 || phdr.p_filesz > 0x7fffffff || phdr.p_offset > 0xffffffff) {
                return ORBIS_KERNEL_ERROR_ENOEXEC;
            }
            break;
        default:
            break;
        }

        switch (phdr.p_type) {
        case PT_LOAD:
        case PT_SCE_RELRO: {
            if ((phdr.p_align | phdr.p_offset | phdr.p_vaddr) % BlockAlign != 0 ||
                phdr.p_vaddr > ~0ull - phdr.p_memsz - GUEST_PAGE_SIZE) {
                return ORBIS_KERNEL_ERROR_ENOEXEC;
            }
            imgp.min_addr = std::min(imgp.min_addr, phdr.p_vaddr);
            imgp.max_addr =
                std::max(imgp.max_addr, Common::AlignUp(phdr.p_vaddr + phdr.p_memsz, BlockAlign));
            if (phdr.p_type == PT_SCE_RELRO) {
                imgp.relro = &phdr;
            } else if (phdr.p_flags & PF_EXEC) {
                imgp.text = &phdr;
            } else if (!imgp.data) {
                imgp.data = &phdr;
            }
            break;
        }
        case PT_TLS:
            if (phdr.p_align > 0x20 || (phdr.p_align && !std::has_single_bit(phdr.p_align))) {
                return ORBIS_KERNEL_ERROR_ENOEXEC;
            }
            break;
        case PT_DYNAMIC:
            imgp.dynamic = &phdr;
            break;
        case PT_SCE_DYNLIBDATA:
            imgp.dynlib_data = &phdr;
            break;
        default:
            break;
        }
    }

    if (imgp.min_addr == ~0ull || imgp.max_addr == 0 ||
        (imgp.dynamic &&
         (!imgp.dynamic->p_filesz || !imgp.dynlib_data || !imgp.dynlib_data->p_filesz))) {
        return ORBIS_KERNEL_ERROR_EINVAL;
    }
    if (imgp.relro && (!imgp.text || !imgp.relro->p_vaddr || !imgp.relro->p_memsz)) {
        return ORBIS_KERNEL_ERROR_EINVAL;
    }
    return 0;
}

struct ModuleBudgetInfo {
    BudgetPtype budget_ptype;
    VmContainer vm_container;
    bool wire;
    bool use_2mb;
    bool skip_2mb_precheck;
};

static ModuleBudgetInfo ClassifyModule(const LibraryInfo& obj, BudgetPtype process_budget) {
    ModuleBudgetInfo info{};

    const auto filename = obj.lib_path.filename().string();
    const bool is_libc_or_fios = (filename == "libc.prx" || filename == "libSceFios2.prx");
    if (obj.IsSystemLib() && !is_libc_or_fios) {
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

void UnloadSelfFromMemory(LibraryInfo& obj) {
    if (obj.relocbase == 0 || !obj.memory) {
        return;
    }
#ifdef ARCH_X86_64
    UnregisterPatchModule(reinterpret_cast<void*>(obj.relocbase));
#endif
    static constexpr u64 TrampolineSize = 8_MB;
    if (obj.wired_size != 0) {
        obj.memory->GetBudget().ReleaseWire(obj.wired_budget_ptype, obj.wired_size);
        obj.wired_size = 0;
        obj.wired_budget_ptype = BudgetPtype::Invalid;
    }
    obj.memory->UnmapMemory(obj.relocbase, obj.mapsize + TrampolineSize);
    obj.relocbase = 0;
}

s32 SelfLoadSharedObject(LibraryInfo& obj, bool is_dynamic) {
    const auto& path = obj.lib_path;
    auto* mounts = Common::Singleton<FileSys::MntPoints>::Instance();
    const auto guest_path = path.generic_string();
    std::unique_ptr<FileSys::IFile> handle;
    if (!guest_path.empty() && guest_path.front() == '/') {
        handle = mounts->Open(guest_path, false);
    }
    if (!handle) {
        if (!std::filesystem::exists(path)) {
            LOG_ERROR(Core_Linker, "Provided file {} does not exist", path.string());
            return ORBIS_KERNEL_ERROR_ENOENT;
        }
        auto host =
            std::make_unique<FileSys::HostFile>(path, Common::FS::FileAccessMode::Read, true);
        if (!host->IsOpen()) {
            LOG_ERROR(Core_Linker, "Provided file {} could not be opened", path.string());
            return ORBIS_KERNEL_ERROR_ENOENT;
        }
        handle = std::move(host);
    }
    if (handle->Size() < 0x20) {
        LOG_ERROR(
            Core_Linker,
            "Provided file {} is not valid ELF file. This usually indicates a corrupted dump.",
            path.string());
        return ORBIS_KERNEL_ERROR_ENOEXEC;
    }
    obj.elf.Open(std::move(handle));
    if (!obj.elf.IsElfFile()) {
        LOG_ERROR(
            Core_Linker,
            "Provided file {} is not valid ELF file. This usually indicates a corrupted dump.",
            path.string());
        return ORBIS_KERNEL_ERROR_ENOEXEC;
    }
    static constexpr u64 TrampolineSize = 8_MB;

    const auto elf_header = obj.elf.GetElfHeader();
    const auto type = elf_header.e_type;
    if ((is_dynamic && type != ET_SCE_DYNAMIC) ||
        (!is_dynamic && type != ET_SCE_DYNEXEC && type != ET_SCE_EXEC && type != ET_EXEC)) {
        LOG_ERROR(Core_Linker, "Invalid ELF type {:#x} in {} (is_dynamic={})",
                  static_cast<u16>(type), path.string(), is_dynamic);
        return ORBIS_KERNEL_ERROR_ENOEXEC;
    }
    const auto elf_pheader = obj.elf.GetProgramHeader();
    ImageParams imgp;
    if (const auto error = ScanPhdr(imgp, elf_pheader); error != 0) {
        LOG_ERROR(Core_Linker, "Invalid program headers in {}: {:#x}", path.string(), error);
        return error;
    }
    if (type == ET_SCE_DYNEXEC && !imgp.dynamic) {
        LOG_ERROR(Core_Linker, "Missing PT_DYNAMIC segment in {}", path.string());
        return ORBIS_KERNEL_ERROR_ENOEXEC;
    }
    const u64 base_size = imgp.max_addr;
    obj.mapsize = Common::AlignUp(base_size, GUEST_PAGE_SIZE);

    auto& vm_map = obj.memory->GetVmMap();
    auto& address_space = obj.memory->GetAddressSpace();

    const auto* proc = Core::TryCurProc();
    const BudgetPtype process_budget =
        (proc != nullptr &&
         proc->process_type == Libraries::Kernel::ORBIS_KERNEL_PROCESS_TYPE_SYSTEM)
            ? BudgetPtype::System
            : BudgetPtype::BigApp;
    const auto mod_info = ClassifyModule(obj, process_budget);
    if (is_dynamic) {
        obj.relocbase =
            mod_info.budget_ptype == BudgetPtype::System ? 0x800000000ULL : 0x80000000ULL;
    }
    s32 result =
        vm_map.MapMemory(&obj.relocbase, obj.mapsize + TrampolineSize, MemoryProt::NoAccess,
                         MemoryProt::NoAccess, MemoryMapFlags::Void, nullptr, 0, obj.name);
    if (result != ORBIS_OK) {
        LOG_ERROR(Core_Linker, "Failed to map module {}: {:#x}", obj.name, result);
        return result;
    }
    if (imgp.text) {
        obj.mapbase = obj.relocbase + imgp.text->p_vaddr;
        obj.text_size = imgp.text->p_memsz;
    }
    if (imgp.data) {
        obj.data_addr = obj.relocbase + imgp.data->p_vaddr;
        obj.data_size = imgp.data->p_memsz;
    }
    LOG_INFO(Core_Linker, "Loading module {} to {:#x}", obj.name, obj.relocbase);

#ifdef ARCH_X86_64
    VAddr trampoline_addr = obj.relocbase + obj.mapsize;
    ASSERT(address_space.Map(trampoline_addr, TrampolineSize, -1, true) ==
           reinterpret_cast<void*>(trampoline_addr));
    RegisterPatchModule(reinterpret_cast<void*>(obj.relocbase), obj.mapsize,
                        reinterpret_cast<void*>(trampoline_addr), TrampolineSize);
#endif

    auto object = std::make_shared<VmObject>();
    object->type = VmObjectType::Self;
    object->budget_ptype = mod_info.budget_ptype;

    LOG_INFO(Core_Linker, "======== Load Module to Memory ========");
    LOG_INFO(Core_Linker, "base_virtual_addr ......: {:#018x}", obj.relocbase);
    LOG_INFO(Core_Linker, "base_size ..............: {:#018x}", base_size);
    LOG_INFO(Core_Linker, "aligned_base_size ......: {:#018x}", obj.mapsize);

    const auto add_segment = [&](u16 i, bool do_map = true) -> s32 {
        const elf_program_header& phdr = elf_pheader[i];
        VAddr segment_vaddr = obj.relocbase + phdr.p_vaddr;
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

            s32 map_result =
                vm_map.MapMemory(&segment_vaddr, segment_size, segment_prot, MemoryProt::All,
                                 MemoryMapFlags::Fixed, object, i, obj.name);
            if (map_result != ORBIS_OK) {
                return map_result;
            }
            if (!obj.elf.TryLoadSegment(segment_vaddr, phdr.p_offset, phdr.p_filesz)) {
                return ORBIS_KERNEL_ERROR_ENOEXEC;
            }

            if (mod_info.wire) {
                obj.memory->GetBudget().ReserveWire(mod_info.budget_ptype, segment_size);
                obj.wired_budget_ptype = mod_info.budget_ptype;
                obj.wired_size += segment_size;
            }
        }
        if (obj.info.num_segments < SCE_DBG_MAX_SEGMENTS) {
            auto& segment = obj.info.segments[obj.info.num_segments++];
            segment.address = segment_vaddr;
            segment.prot = phdr.p_flags;
            segment.size = segment_size;
        } else {
            LOG_ERROR(Core_Linker, "Attempting to add too many segments!");
        }
        if (phdr.p_type == PT_LOAD && obj.ex_segment_count < SCE_DBG_MAX_SEGMENTS) {
            bool duplicate = false;
            for (u32 k = 0; k < obj.ex_segment_count; ++k) {
                if (obj.ex_segments[k].address == segment_vaddr &&
                    obj.ex_segments[k].size == segment_size) {
                    duplicate = true;
                    break;
                }
            }
            if (!duplicate) {
                auto& ex_seg = obj.ex_segments[obj.ex_segment_count++];
                ex_seg.address = segment_vaddr;
                ex_seg.prot = phdr.p_flags;
                ex_seg.size = segment_size;
            }
        }
        return ORBIS_OK;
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
        const auto header_type = obj.elf.ElfPheaderTypeStr(elf_pheader[i].p_type);
        switch (elf_pheader[i].p_type) {
        case PT_LOAD:
        case PT_SCE_RELRO: {
            if (elf_pheader[i].p_memsz == 0) {
                LOG_ERROR(Core_Linker, "p_memsz==0 in type {}", header_type);
                continue;
            }

            const u64 segment_addr = elf_pheader[i].p_vaddr + obj.relocbase;
            const u64 segment_file_size = elf_pheader[i].p_filesz;
            const u64 segment_memory_size = GetAlignedSize(elf_pheader[i]);
            const auto segment_mode = obj.elf.ElfPheaderFlagsStr(elf_pheader[i].p_flags);
            LOG_INFO(Core_Linker, "program header = [{}] type = {}", i, header_type);
            LOG_INFO(Core_Linker, "segment_addr ..........: {:#018x}", segment_addr);
            LOG_INFO(Core_Linker, "segment_file_size .....: {:#018x}", segment_file_size);
            LOG_INFO(Core_Linker, "segment_memory_size ...: {:#018x}", segment_memory_size);
            LOG_INFO(Core_Linker, "segment_mode ..........: {}", segment_mode);

            if (const s32 err = add_segment(i); err != ORBIS_OK) {
                return err;
            }
            if (elf_pheader[i].p_type == PT_SCE_RELRO) {
                obj.relro_addr = segment_addr;
                obj.relro_size = segment_memory_size;
            }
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
                obj.dynamic.resize(elf_pheader[i].p_filesz);
                const VAddr segment_addr = std::bit_cast<VAddr>(obj.dynamic.data());
                if (!obj.elf.TryLoadSegment(segment_addr, elf_pheader[i].p_offset,
                                            elf_pheader[i].p_filesz)) {
                    return ORBIS_KERNEL_ERROR_ENOEXEC;
                }
            } else {
                LOG_ERROR(Core_Linker, "p_filesz==0 in type {}", header_type);
            }
            break;
        case PT_SCE_DYNLIBDATA:
            if (elf_pheader[i].p_filesz != 0) {
                obj.sce_dynlib_data.resize(elf_pheader[i].p_filesz);
                const VAddr segment_addr = std::bit_cast<VAddr>(obj.sce_dynlib_data.data());
                if (!obj.elf.TryLoadSegment(segment_addr, elf_pheader[i].p_offset,
                                            elf_pheader[i].p_filesz)) {
                    return ORBIS_KERNEL_ERROR_ENOEXEC;
                }
            } else {
                LOG_ERROR(Core_Linker, "p_filesz==0 in type {}", header_type);
            }
            break;
        case PT_TLS:
            obj.tls.init_image_size = elf_pheader[i].p_filesz;
            obj.tls.align = elf_pheader[i].p_align;
            obj.tls.image_virtual_addr = elf_pheader[i].p_vaddr + obj.relocbase;
            obj.tls.image_size = elf_pheader[i].p_memsz;
            LOG_INFO(Core_Linker, "TLS virtual address = {:#x}", obj.tls.image_virtual_addr);
            LOG_INFO(Core_Linker, "TLS image size      = {}", obj.tls.image_size);
            break;
        case PT_SCE_PROCPARAM:
            obj.proc_param_virtual_addr = elf_pheader[i].p_vaddr + obj.relocbase;
            break;
        case PT_SCE_MODULE_PARAM:
            obj.module_param_virtual_addr = elf_pheader[i].p_vaddr + obj.relocbase;
            break;
        case PT_INTERP: {
            if (elf_pheader[i].p_filesz != 0) {
                obj.interpreter_path.resize(elf_pheader[i].p_filesz);
                if (!obj.elf.TryLoadSegment(std::bit_cast<VAddr>(obj.interpreter_path.data()),
                                            elf_pheader[i].p_offset, elf_pheader[i].p_filesz)) {
                    LOG_WARNING(Core_Linker, "Unable to read {} segment of module {}", header_type,
                                obj.name);
                    obj.interpreter_path.clear();
                    break;
                }
                while (!obj.interpreter_path.empty() && obj.interpreter_path.back() == '\0') {
                    obj.interpreter_path.pop_back();
                }
                LOG_INFO(Core_Linker, "Module interpreter: '{}'", obj.interpreter_path);
            }
            break;
        }
        case PT_SCE_COMMENT: {
            if (elf_pheader[i].p_filesz != 0) {
                obj.comment.resize(elf_pheader[i].p_filesz);
                if (!obj.elf.TryLoadSegment(std::bit_cast<VAddr>(obj.comment.data()),
                                            elf_pheader[i].p_offset, elf_pheader[i].p_filesz)) {
                    LOG_WARNING(Core_Linker, "Unable to read {} segment of module {}", header_type,
                                obj.name);
                    obj.comment.clear();
                    break;
                }
                if (obj.comment.starts_with("PATH") && obj.comment.size() > 12) {
                    obj.comment = obj.comment.substr(12);
                    obj.comment = obj.comment.substr(0, obj.comment.find('\0'));
                } else {
                    for (char& c : obj.comment) {
                        if (c == '\0') {
                            c = ' ';
                        }
                    }
                    while (!obj.comment.empty() &&
                           (obj.comment.back() == ' ' || obj.comment.back() == '\0')) {
                        obj.comment.pop_back();
                    }
                }
                LOG_INFO(Core_Linker, "Module comment: '{}'", obj.comment);
            }
            break;
        }
        case PT_SCE_LIBVERSION: {
            if (elf_pheader[i].p_filesz != 0) {
                std::vector<u8> libver_data(elf_pheader[i].p_filesz);
                if (!obj.elf.TryLoadSegment(std::bit_cast<VAddr>(libver_data.data()),
                                            elf_pheader[i].p_offset, elf_pheader[i].p_filesz)) {
                    LOG_WARNING(Core_Linker, "Unable to read {} segment of module {}", header_type,
                                obj.name);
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
                            const u32 sdk_ver = (u32(ver_bytes[0]) << 24) |
                                                (u32(ver_bytes[1]) << 16) |
                                                (u32(ver_bytes[2]) << 8) | u32(ver_bytes[3]);
                            obj.sdk_version = sdk_ver;
                            LOG_INFO(Core_Linker, "SCE SDK version: {:x}.{:02x} [{:#010x}]",
                                     ver_bytes[0], ver_bytes[1], sdk_ver);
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
            obj.eh_frame_hdr_addr = elf_pheader[i].p_vaddr;
            obj.eh_frame_hdr_size = elf_pheader[i].p_memsz;
            const VAddr eh_hdr_start = obj.relocbase + obj.eh_frame_hdr_addr;
            const VAddr eh_hdr_end = eh_hdr_start + obj.eh_frame_hdr_size;
            Dwarf::EHHeaderInfo hdr_info;
            if (Dwarf::DecodeEHHdr(eh_hdr_start, eh_hdr_end, hdr_info)) {
#ifdef ARCH_X86_64
                if (!Dwarf::DecodeEHHdrTable(hdr_info, eh_hdr_end, function_starts)) {
                    LOG_ERROR(Core_Linker, "Failed to decode EH frame search table for {}",
                              obj.name);
                }
#endif
                obj.eh_frame_addr = hdr_info.eh_frame_ptr - obj.relocbase;
                if (obj.eh_frame_hdr_addr > obj.eh_frame_addr) {
                    obj.eh_frame_size = (obj.eh_frame_hdr_addr - obj.eh_frame_addr);
                } else {
                    obj.eh_frame_size = (obj.mapsize - obj.eh_frame_hdr_addr);
                }
            }
            break;
        }
        default:
            LOG_ERROR(Core_Linker, "Unimplemented type {}", header_type);
        }
    }

    const VAddr entry_addr = obj.relocbase + obj.elf.GetElfEntry();
    LOG_INFO(Core_Linker, "program entry addr ..........: {:#018x}", entry_addr);

    if (MemoryPatcher::g_eboot_address == 0) {
        std::string lower_name = obj.name;
        std::ranges::transform(lower_name, lower_name.begin(),
                               [](unsigned char c) { return std::tolower(c); });
        if (lower_name == "eboot.bin" || lower_name.ends_with(".elf")) {
            MemoryPatcher::g_eboot_address = obj.relocbase;
            MemoryPatcher::g_eboot_image_size = base_size;
            MemoryPatcher::g_eboot_name = obj.name;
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
                            obj.name);
            }
        } else if (red_zone_protection) {
            LOG_DEBUG(
                Core_Linker,
                "Windows guest red-zone static patching for {}: {} functions, {} instructions, "
                "{} red-zone functions, {}/{} memory instructions patched "
                "({} short, {} stack-dependent, {} control-flow, {} unrelocatable), "
                "{}/{} short CPU patches applied ({} unsupported), {} indirect red-zone "
                "functions",
                obj.name, total.function_count, total.instruction_count,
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
                    obj.name, total.stack_dependent_memory_instruction_count,
                    total.control_flow_memory_instruction_count,
                    total.unrelocatable_memory_instruction_count,
                    total.unsupported_cpu_patch_instruction_count);
            }
        } else {
            LOG_INFO(Core_Linker,
                     "Static CPU patching for {}: {} functions, {} instructions patched in place, "
                     "{}/{} short instructions relocated ({} left to the exception handler); "
                     "outside functions: {} patched in place, {} left to the exception handler",
                     obj.name, total.function_count, total.inplace_cpu_patch_instruction_count,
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
    return 0;
}

static PS4_SYSV_ABI void ProgramExitFunc() {
    LOG_ERROR(Core_Linker, "Exit function called");
    if (Core::CurProc().pid != Core::PrimaryProc().pid) {
        Libraries::Kernel::exit(0);
    }
}

static PS4_SYSV_ABI void* RunMainEntry [[noreturn]](EntryParams* params) {
#ifdef ARCH_X86_64
    asm volatile("andq $-16, %%rsp\n"
                 "subq $8, %%rsp\n"
                 "pushq 8(%1)\n"
                 "pushq 0(%1)\n"
                 "movq %1, %%rdi\n"
                 "movq %2, %%rsi\n"
                 "jmp *%0\n"
                 :
                 : "r"(params->entry_addr), "r"(params), "r"(ProgramExitFunc)
                 : "rax", "rsi", "rdi");
    UNREACHABLE();
#else
    UNREACHABLE_MSG("RunMainEntry unimplemented for current architecture.");
#endif
}

static u64 ResolveExecAuthId(const Proc& p, const LibraryInfo* exe) {
    if (exe != nullptr) {
        if (const u64 self_auth_id = exe->elf.GetSelfAuthId(); self_auth_id != 0) {
            return self_auth_id;
        }
    }
    if (exe != nullptr && !exe->lib_path.empty()) {
        auto host_path = exe->lib_path;
        const auto guest_str = host_path.generic_string();
        if (!guest_str.empty() && guest_str.front() == '/') {
            if (const auto resolved =
                    Common::Singleton<FileSys::MntPoints>::Instance()->GetHostPath(guest_str);
                !resolved.empty()) {
                host_path = resolved;
            }
        }
        const auto& user_dir = Common::FS::GetUserPath(Common::FS::PathType::UserDir);
        const auto is_under = [&](const std::filesystem::path& dir) {
            std::error_code ec;
            const auto rel = std::filesystem::relative(host_path, dir, ec);
            return !ec && !rel.empty() && *rel.begin() != "..";
        };
        if (is_under(user_dir / "system_ex")) {
            return 0x380000000000000fULL;
        }
        if (is_under(user_dir / "system")) {
            return 0x3800000000000001ULL;
        }
    }
    if (p.process_type == Libraries::Kernel::ORBIS_KERNEL_PROCESS_TYPE_SYSTEM ||
        p.p_dynlib.is_system_proc) {
        return 0x3800000000000001ULL;
    }
    return 0;
}

void ExecSelfImgact(Proc& p, const std::vector<std::string>& args) {
    ScopedCurProc proc_scope{&p};
    auto& dl = p.p_dynlib;
    if (p.auth_id == 0) {
        p.auth_id = ResolveExecAuthId(p, dl.libprogram);
    }
    if (EmulatorSettings.IsDebugDump()) {
        dl.DebugDump();
    }

    LibraryInfo* module = dl.libprogram;
    const auto& libc_internal_path =
        EmulatorSettings.GetSysModulesDir() / "libSceLibcInternal.sprx";
    auto* libc_internal = std::filesystem::exists(libc_internal_path)
                              ? dl.ProcInitializeStep3(libc_internal_path)
                              : nullptr;
    if (!libc_internal) {
        LOG_INFO(Core_Linker, "Can't Load libSceLibcInternal.sprx switching to HLE");
        Libraries::LibcInternal::RegisterLib(&dl.hle_symbols);
    }

    dl.LoadRelocate(true);

    PS4_SYSV_ABI s32 (*malloc_init)() = nullptr;
    PS4_SYSV_ABI void (*sceLibcInternalMemoryMutexEnable)() = nullptr;

    if (libc_internal) {
        malloc_init =
            reinterpret_cast<PS4_SYSV_ABI s32 (*)()>(dl.Dlsym(libc_internal->id, "_malloc_init"));
        sceLibcInternalMemoryMutexEnable = reinterpret_cast<PS4_SYSV_ABI void (*)()>(
            dl.Dlsym(libc_internal->id, "sceLibcInternalMemoryMutexEnable"));
    }

    u64 fmem_size = ORBIS_KERNEL_FLEXIBLE_MEMORY_SIZE;
    bool use_extended_mem1 = true, use_extended_mem2 = true;

    const auto* proc_param = dl.GetProcParam();
    ASSERT(proc_param);
    if (proc_param->sdk_version != 0 && p.compiled_sdk_version == 0) {
        p.compiled_sdk_version = static_cast<u32>(proc_param->sdk_version);
    }

    Core::OrbisKernelMemParam mem_param{};
    if (proc_param->size >= offsetof(OrbisProcParam, mem_param) + sizeof(OrbisKernelMemParam*)) {
        if (proc_param->mem_param) {
            mem_param = *proc_param->mem_param;
            if (mem_param.size >=
                offsetof(OrbisKernelMemParam, flexible_memory_size) + sizeof(u64*)) {
                if (const auto* flexible_size = mem_param.flexible_memory_size) {
                    fmem_size = *flexible_size + ORBIS_KERNEL_FLEXIBLE_MEMORY_BASE;
                }
            }
        }
    }

    if (mem_param.size < offsetof(OrbisKernelMemParam, extended_memory_1) + sizeof(u64*)) {
        mem_param.extended_memory_1 = nullptr;
    }
    if (mem_param.size < offsetof(OrbisKernelMemParam, extended_memory_2) + sizeof(u64*)) {
        mem_param.extended_memory_2 = nullptr;
    }

    const u64 sdk_ver = proc_param->sdk_version;
    if (sdk_ver < Common::ElfInfo::FW_500) {
        use_extended_mem1 = mem_param.extended_memory_1 ? *mem_param.extended_memory_1 : false;
        use_extended_mem2 = mem_param.extended_memory_2 ? *mem_param.extended_memory_2 : false;
    }

    if (p.pid == PrimaryProc().pid) {
        dl.p_vmspace->SetupMemoryRegions(fmem_size, use_extended_mem1, use_extended_mem2);
    }

    p.entry_args = args;

    p.main_thread.Run([&p, &dl, module, libc_internal, malloc_init,
                       sceLibcInternalMemoryMutexEnable](std::stop_token) {
        SetCurProc(&p);
        Common::SetCurrentThreadName((p.pid == PrimaryProc().pid
                                          ? std::string("Game:Main")
                                          : fmt::format("Proc{}:Main", p.pid))
                                         .c_str());

#ifndef _WIN32
        sigset_t emptyset;
        sigemptyset(&emptyset);
        pthread_sigmask(SIG_SETMASK, &emptyset, nullptr);
#endif
        if (p.pid == PrimaryProc().pid) {
            if (auto& ipc = IPC::Instance()) {
                ipc.WaitForStart();
            }
        }

        if (libc_internal) {
            libc_internal->CallInit(0, nullptr, nullptr);

            if (malloc_init && sceLibcInternalMemoryMutexEnable) {
                s32 ret = malloc_init();
                ASSERT_MSG(ret == 0, "malloc_init failed");
                sceLibcInternalMemoryMutexEnable();
            }
        }

        Libraries::SysModule::sceSysmodulePreloadModuleForLibkernel();

        std::string_view id = Common::ElfInfo::Instance().GameSerial();
        const auto& custom_mod_directory =
            Common::FS::GetUserPath(Common::FS::PathType::CustomModulesDir) / id;
        if (!std::filesystem::exists(custom_mod_directory)) {
            std::filesystem::create_directory(custom_mod_directory);
        }
        for (const auto& entry : std::filesystem::directory_iterator(custom_mod_directory)) {
            if (entry.is_regular_file()) {
                LOG_INFO(Core_Linker, "Loading custom module: {}",
                         fmt::UTF(entry.path().u8string()));
                if (dl.LoadStartModule(entry.path(), 0, nullptr, nullptr) == -1) {
                    LOG_ERROR(Core_Linker, "Failed to load custom module: {}",
                              fmt::UTF(entry.path().u8string()));
                }
            }
        }

        if (p.pid == PrimaryProc().pid) {
            PAddr phys_addr{};
            s32 result = Libraries::Kernel::sceKernelAllocateDirectMemory(
                0, Libraries::Kernel::sceKernelGetDirectMemorySize(), 0x10000, 0x10000, 3,
                &phys_addr);
            if (result == 0) {
                VAddr addr = 0xfe0000000;
                result = Libraries::Kernel::sceKernelMapNamedDirectMemory(
                    &addr, 0x10000, 0x13, 0, phys_addr, 0x10000, "SceGnmDriver");
            }
            ASSERT_MSG(result == 0, "Unable to emulate libSceGnmDriver initialization");
        }

        EntryParams& params = p.entry_params;
        constexpr int MaxArgs = 32;
        params.argc = std::min<int>(static_cast<int>(p.entry_args.size()), MaxArgs);
        int pos = 0;
        for (int i = 0; i < params.argc; i++) {
            params.argv[pos++] = p.entry_args[i].c_str();
        }
        params.argv[pos++] = nullptr;
        params.argv[pos++] = nullptr;
        params.argv[pos++] = reinterpret_cast<const char*>(6ULL);
        params.argv[pos++] = reinterpret_cast<const char*>(16384ULL);
        params.argv[pos++] = reinterpret_cast<const char*>(23ULL);
        params.argv[pos++] = reinterpret_cast<const char*>(0ULL);
        params.argv[pos++] = nullptr;
        params.argv[pos++] = nullptr;

        params.entry_addr = module->GetEntryAddr();
        RunMainEntry(&params);
    });
}

} // namespace Core
