// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <filesystem>
#include <span>
#include <string>

#include "common/types.h"
#include "core/kernel/errno.h"

namespace Core {

struct LibraryInfo;
struct Proc;

enum class ElfAuxType : u64 {
    Null = 0,
    Phdr = 3,
    Phent = 4,
    Phnum = 5,
    Pagesz = 6,
    Base = 7,
    Flags = 8,
    Entry = 9,
    Execpath = 15,
    Canary = 16,
    Canarylen = 17,
    Osreldate = 18,
    Ncpus = 19,
    Pagesizes = 20,
    Pagesizeslen = 21,
    Stackprot = 23,
};

struct ElfAuxEntry {
    ElfAuxType type;
    u64 value;
};
static_assert(sizeof(ElfAuxEntry) == 0x10);

struct ElfAuxArgs {
    VAddr phdr{};
    u64 phent{};
    u64 phnum{};
    u64 pagesz{};
    VAddr base{};
    u64 flags{};
    VAddr entry{};
    u32 osreldate{};
};

struct ExecStack {
    VAddr stack_start{};
    VAddr user_stack_top{};
    u64 stack_size{};
    VAddr argv{};
    VAddr envp{};
    VAddr exec_path{};
    VAddr canary{};
    VAddr page_sizes{};
    VAddr stack_base{};
    u64 argc{};
    u64 envc{};
    u32 stack_protection{};
};

struct ExecveImage {
    LibraryInfo* main_object{};
    ExecStack stack{};
    ElfAuxArgs auxargs{};
    VAddr entry_addr{};
    VAddr initial_entry_addr{};
};

class MemoryManager;

KernelError KernExecve(Proc& process, const std::filesystem::path& path,
                       std::span<const std::string> argv, std::span<const std::string> envp,
                       ExecveImage& image);

KernelError ExecMapMainStack(MemoryManager& memory, ExecStack& stack);
KernelError ExecCopyoutStrings(LibraryInfo& obj, std::span<const std::string> argv,
                               std::span<const std::string> envp, ExecStack& stack);
KernelError SelfOrbisFixup(const ElfAuxArgs& auxargs, ExecStack& stack);

[[noreturn]] void RunMainEntry(VAddr entry_addr, VAddr stack_base, VAddr exit_proc = 0);

} // namespace Core
