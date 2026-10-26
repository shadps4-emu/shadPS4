// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <cctype>
#include "common/logging/formatter.h"
#include "common/logging/log.h"
#include "common/memory_patcher.h"
#include "core/cpu_patches.h"
#include "core/kernel/dynlib.h"
#include "core/kernel/kernel.h"
#include "core/kernel/self_patches.h"
#include "core/loader/dwarf.h"

namespace Core::SelfPatches {

void SetMainImage(std::string_view name, VAddr image_base, u64 image_size) {
    if (MemoryPatcher::g_eboot_address != 0) {
        return;
    }
    std::string lower_name{name};
    std::ranges::transform(lower_name, lower_name.begin(),
                           [](unsigned char c) { return std::tolower(c); });
    if (lower_name != "eboot.bin" && lower_name != "eboot2.bin" && !lower_name.ends_with(".elf")) {
        return;
    }
    MemoryPatcher::g_eboot_address = image_base;
    MemoryPatcher::g_eboot_image_size = image_size;
    MemoryPatcher::g_eboot_name = name;
    MemoryPatcher::OnGameLoaded();
}

#ifdef ARCH_X86_64
bool UseStaticPatching() {
#if defined(_WIN32)
    return WindowsGuestRedZoneProtection::IsStaticPatchingEnabled();
#else
    return true;
#endif
}

KernelError ReserveTrampoline(VAddr relocbase, u64 mapsize, VmMap& vm_map) {
    VAddr address = relocbase + mapsize;
    return vm_map.MapMemory(&address, TrampolineSize, MemoryProt::NoAccess, MemoryProt::NoAccess,
                            MemoryMapFlags::Void | MemoryMapFlags::Fixed |
                                MemoryMapFlags::NoOverwrite,
                            nullptr, 0, "CPU patch trampolines");
}

KernelError RegisterPatchModule(VAddr image_base, u64 mapsize, AddressSpace& address_space) {
    const VAddr address = image_base + mapsize;
    if (address_space.Map(address, TrampolineSize, -1, true) != reinterpret_cast<void*>(address)) {
        return KernelError::NoMem;
    }
    Core::RegisterPatchModule(reinterpret_cast<void*>(image_base), mapsize,
                              reinterpret_cast<void*>(address), TrampolineSize);
    return KernelError::Ok;
}

void UnregisterPatchModule(VAddr image_base) {
    Core::UnregisterPatchModule(reinterpret_cast<void*>(image_base));
}

void TrackExecutableSegment(VAddr segment_addr, u64 segment_size,
                            std::vector<std::pair<VAddr, u64>>& executable_segments) {
    executable_segments.emplace_back(segment_addr, segment_size);
}

void DecodeFunctionStarts(const Dwarf::EHHeaderInfo& hdr_info, VAddr eh_hdr_end,
                          std::string_view module_name, std::vector<uintptr_t>& function_starts) {
    if (!Dwarf::DecodeEHHdrTable(hdr_info, eh_hdr_end, function_starts)) {
        LOG_ERROR(Core_Linker, "Failed to decode EH frame search table for {}", module_name);
    }
}

void ApplyPatches(std::string_view name, bool use_static_patching,
                  const std::vector<std::pair<VAddr, u64>>& executable_segments,
                  std::vector<uintptr_t>& function_starts) {
    if (!use_static_patching) {
        for (const auto& [segment_addr, segment_size] : executable_segments) {
            PrePatchInstructions(segment_addr, segment_size);
            PatchGuestRdtsc(segment_addr, segment_size, function_starts);
        }
        return;
    }

    const bool red_zone_protection = WindowsGuestRedZoneProtection::IsStaticPatchingEnabled();
    RedZonePatchResult total{};
    for (const auto& [segment_addr, segment_size] : executable_segments) {
        total += red_zone_protection
                     ? PatchRedZoneMemoryInstructions(segment_addr, segment_size, function_starts)
                     : PatchCpuInstructionsStatically(segment_addr, segment_size, function_starts);
    }
    if (total.function_count == 0) {
        for (const auto& [segment_addr, segment_size] : executable_segments) {
            PrePatchInstructions(segment_addr, segment_size);
        }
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
            total.short_memory_instruction_count, total.stack_dependent_memory_instruction_count,
            total.control_flow_memory_instruction_count,
            total.unrelocatable_memory_instruction_count, total.patched_cpu_patch_instruction_count,
            total.cpu_patch_instruction_count, total.unsupported_cpu_patch_instruction_count,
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
}
#endif

} // namespace Core::SelfPatches
