// SPDX-FileCopyrightText: Copyright 2024-2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <filesystem>
#include <span>

#include "common/types.h"
#include "core/loader/elf.h"
#include "core/memory/budget.h"

namespace Core {

class MemoryManager;
class Module;

struct SelfBudgetInfo {
    BudgetPtype budget_ptype;
    VmContainer vm_container;
    bool wire;
    bool use_2mb;
    bool skip_2mb_precheck;
};

SelfBudgetInfo ClassifySelfModule(const std::filesystem::path& path, BudgetPtype process_budget);
u64 CalculateSelfBaseSize(const elf_header& ehdr, std::span<const elf_program_header> phdr);
void LoadSelfToMemory(MemoryManager& memory, Module& module, u32& max_tls_index, bool is_dynamic);
void UnloadSelfFromMemory(MemoryManager& memory, Module& module);

} // namespace Core
