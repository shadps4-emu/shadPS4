// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <string_view>
#include <utility>
#include <vector>
#include "common/arch.h"
#include "common/types.h"
#include "core/kernel/errno.h"

namespace Dwarf {
struct EHHeaderInfo;
}

namespace Core {

struct LibraryInfo;
class AddressSpace;
class VmMap;

namespace SelfPatches {

void SetMainImage(std::string_view name, VAddr image_base, u64 image_size);

#ifdef ARCH_X86_64
static constexpr u64 TrampolineSize = 8_MB;

bool UseStaticPatching();
KernelError ReserveTrampoline(VAddr relocbase, u64 mapsize, VmMap& vm_map);
KernelError RegisterPatchModule(VAddr image_base, u64 mapsize, AddressSpace& address_space);
void UnregisterPatchModule(VAddr image_base);
void TrackExecutableSegment(VAddr segment_addr, u64 segment_size,
                            std::vector<std::pair<VAddr, u64>>& executable_segments);
void DecodeFunctionStarts(const ::Dwarf::EHHeaderInfo& hdr_info, VAddr eh_hdr_end,
                          std::string_view module_name, std::vector<uintptr_t>& function_starts);
void ApplyPatches(std::string_view name, bool use_static_patching,
                  const std::vector<std::pair<VAddr, u64>>& executable_segments,
                  std::vector<uintptr_t>& function_starts);
#else
static constexpr u64 TrampolineSize = 0;
#endif

} // namespace SelfPatches
} // namespace Core
