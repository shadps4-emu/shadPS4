// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <array>
#include <cstring>
#include <random>
#include <string>

#include "common/alignment.h"
#include "common/arch.h"
#include "core/kernel/dynlib.h"
#include "core/kernel/exec.h"
#include "core/kernel/kernel.h"
#include "core/kernel/process.h"
#include "core/kernel/self.h"

namespace Core {

KernelError KernExecve(Proc& process, const std::filesystem::path& path,
                       std::span<const std::string> argv, std::span<const std::string> envp,
                       ExecveImage& image) {
    image = {};

    auto& dynlibs = process.p_dynlib;
    if (const KernelError error = ExecSelfImgact(process, path, image); error != KernelError::Ok) {
        return error;
    }
    auto* main_object = image.main_object;
    const auto abort_exec = [&](KernelError error) {
        if (image.stack.stack_size != 0 && dynlibs.p_vmspace) {
            dynlibs.p_vmspace->UnmapMemory(image.stack.stack_start, image.stack.stack_size);
        }
        dynlibs.AbortExec();
        image = {};
        return error;
    };

    if (dynlibs.libprogram != main_object) {
        return abort_exec(KernelError::NoExec);
    }

    if (const KernelError error = ExecCopyoutStrings(*main_object, argv, envp, image.stack);
        error != KernelError::Ok) {
        return abort_exec(error);
    }
    if (const KernelError error = SelfOrbisFixup(image.auxargs, image.stack);
        error != KernelError::Ok) {
        return abort_exec(error);
    }

    image.initial_entry_addr = image.entry_addr;
    if (const KernelError error =
            dynlibs.ProcInitializeStep3(process.hle_modules, image.initial_entry_addr);
        error != KernelError::Ok) {
        return abort_exec(error);
    }
    process.initial_stack_start = image.stack.stack_start;
    process.initial_stack_size = image.stack.stack_size;
    return KernelError::Ok;
}

namespace {

constexpr VAddr DefaultUserStackTop = 0x7eeffc000;
constexpr u64 DefaultMaxStackSize = 2_MB;
constexpr VAddr ChildStackArenaMin = 0x702000000;
constexpr u64 PrimaryStackReserve = 256_MB;
constexpr std::array<u64, 4> ChildStackWindowSizes{256_MB, 128_MB, 64_MB, 32_MB};
constexpr u64 MaxArgumentStringBytes = 0x40000;
constexpr u64 AuxVectorEntryCapacity = 16;
constexpr u64 AuxVectorGuardSize = 0x1058;

} // namespace

[[noreturn]] void RunMainEntry(VAddr entry_addr, VAddr stack_base, VAddr exit_proc) {
#ifdef ARCH_X86_64
    static constexpr u32 OrbisMxcsr = 0x9fc0;
    static constexpr u16 OrbisFpucw = 0x037f;
    asm volatile("ldmxcsr %[mxcsr]\n"
                 "fldcw %[fpucw]\n"
                 "movq %%rdi, %%rsp\n"
                 "subq $8, %%rsp\n"
                 "andq $-16, %%rsp\n"
                 "orq $8, %%rsp\n"
                 "xorq %%rbx, %%rbx\n"
                 "xorq %%rbp, %%rbp\n"
                 "xorq %%rdx, %%rdx\n"
                 "xorq %%rcx, %%rcx\n"
                 "xorq %%r8, %%r8\n"
                 "xorq %%r9, %%r9\n"
                 "xorq %%r10, %%r10\n"
                 "xorq %%r11, %%r11\n"
                 "xorq %%r12, %%r12\n"
                 "xorq %%r13, %%r13\n"
                 "xorq %%r14, %%r14\n"
                 "xorq %%r15, %%r15\n"
                 "pushq $0x202\n"
                 "popfq\n"
                 "pushq %%rax\n"
                 "xorq %%rax, %%rax\n"
                 "retq\n"
                 :
                 : "a"(entry_addr), "D"(stack_base),
                   "S"(exit_proc), [mxcsr] "m"(OrbisMxcsr), [fpucw] "m"(OrbisFpucw)
                 : "memory", "cc", "rbx", "rbp", "rdx", "rcx", "r8", "r9", "r10", "r11", "r12",
                   "r13", "r14", "r15");
#else
    UNREACHABLE_MSG("RunMainEntry is only implemented for x86-64.");
#endif
    __builtin_unreachable();
}

KernelError ExecCopyoutStrings(LibraryInfo& obj, std::span<const std::string> argv,
                               std::span<const std::string> envp, ExecStack& stack) {
    if (stack.user_stack_top == 0 || stack.stack_size == 0) {
        return KernelError::Inval;
    }
    constexpr u64 ps_strings_size = 0x20;
    const VAddr ps_strings_addr = stack.user_stack_top - ps_strings_size;
    const std::string& exec_path = obj.lib_path;
    const u64 exec_path_size = exec_path.empty() ? 0 : exec_path.size() + 1;
    const VAddr exec_path_addr = ps_strings_addr - exec_path_size;
    const VAddr canary_addr = exec_path_addr - 0x40;
    const VAddr page_sizes_addr = exec_path_addr - 0x58;

    stack.argc = argv.size();
    stack.envc = envp.size();
    u64 string_bytes{};
    for (const auto& arg : argv) {
        if (arg.size() + 1 > MaxArgumentStringBytes - string_bytes) {
            return KernelError::TooBig;
        }
        string_bytes += arg.size() + 1;
    }
    for (const auto& env : envp) {
        if (env.size() + 1 > MaxArgumentStringBytes - string_bytes) {
            return KernelError::TooBig;
        }
        string_bytes += env.size() + 1;
    }

    const u64 aligned_string_bytes = Common::AlignUp(string_bytes, 8);
    const u64 aligned_path_bytes = Common::AlignUp(exec_path_size, 8);
    const u64 vector_size =
        (stack.argc + stack.envc + 2) * sizeof(u64) + AuxVectorEntryCapacity * sizeof(ElfAuxEntry);
    if (aligned_string_bytes + aligned_path_bytes + AuxVectorGuardSize + vector_size + sizeof(u64) >
        ps_strings_addr - stack.stack_start) {
        return KernelError::TooBig;
    }

    if (exec_path_size != 0) {
        std::memcpy(reinterpret_cast<void*>(exec_path_addr), exec_path.c_str(), exec_path_size);
        stack.exec_path = exec_path_addr;
    }
    const VAddr string_area =
        ps_strings_addr - AuxVectorGuardSize - aligned_path_bytes - aligned_string_bytes;

    std::array<u8, 64> canary{};
    constexpr std::array<u64, 3> page_sizes{GUEST_PAGE_SIZE, 2_MB, 0};
    std::random_device random;
    for (auto& byte : canary) {
        byte = static_cast<u8>(random());
    }
    std::memcpy(reinterpret_cast<void*>(canary_addr), canary.data(), canary.size());
    std::memcpy(reinterpret_cast<void*>(page_sizes_addr), page_sizes.data(), sizeof(page_sizes));
    stack.canary = canary_addr;
    stack.page_sizes = page_sizes_addr;

    stack.argv = string_area - vector_size;
    stack.envp = stack.argv + (stack.argc + 1) * sizeof(u64);
    stack.stack_protection = static_cast<u32>(MemoryProt::CpuReadWrite);
    auto* vector = reinterpret_cast<VAddr*>(stack.argv);
    VAddr cursor = string_area;
    for (const auto& arg : argv) {
        *vector++ = cursor;
        std::memcpy(reinterpret_cast<void*>(cursor), arg.c_str(), arg.size() + 1);
        cursor += arg.size() + 1;
    }
    *vector++ = 0;
    for (const auto& env : envp) {
        *vector++ = cursor;
        std::memcpy(reinterpret_cast<void*>(cursor), env.c_str(), env.size() + 1);
        cursor += env.size() + 1;
    }
    *vector = 0;

    struct PsStrings {
        VAddr argv;
        u32 argc;
        u32 padding;
        VAddr envp;
        u32 envc;
        u32 padding2;
    };
    static_assert(sizeof(PsStrings) == ps_strings_size);
    *reinterpret_cast<PsStrings*>(ps_strings_addr) = {
        .argv = stack.argv,
        .argc = static_cast<u32>(stack.argc),
        .padding = 0,
        .envp = stack.envp,
        .envc = static_cast<u32>(stack.envc),
        .padding2 = 0,
    };
    return KernelError::Ok;
}

KernelError ExecMapMainStack(MemoryManager& memory, ExecStack& stack) {
    // TODO: add exec_new_vmspace map replacement, sysvec ASLR/shared page, and stack wiring.
    stack.stack_size = DefaultMaxStackSize;
    stack.stack_protection = static_cast<u32>(MemoryProt::CpuReadWrite);
    if (!Core::CurProc().p_dynlib.is_system_proc &&
        memory.GetVmMap().GetProcessBudget() == BudgetPtype::BigApp) {
        memory.GrowBigAppFmem(stack.stack_size);
    }
    if (&Core::CurProc() == &Core::PrimaryProc()) {
        stack.user_stack_top = DefaultUserStackTop;
        stack.stack_start = stack.user_stack_top - stack.stack_size;
        VAddr map_addr = stack.stack_start;
        const KernelError error =
            memory.MapMemory(&map_addr, stack.stack_size, MemoryProt::CpuReadWrite,
                             MemoryMapFlags::Fixed | MemoryMapFlags::Stack | MemoryMapFlags::Anon,
                             -1, 0, "main stack");
        if (error != KernelError::Ok) {
            stack = {};
        }
        return error;
    }

    constexpr VAddr ChildStackArenaMax = DefaultUserStackTop - PrimaryStackReserve;
    for (const u64 window_size : ChildStackWindowSizes) {
        VAddr search_start = ChildStackArenaMin;
        while (search_start + window_size <= ChildStackArenaMax) {
            VAddr window_start{};
            {
                auto& vm_map = memory.GetVmMap();
                std::scoped_lock lk{vm_map.lock};
                window_start = vm_map.FindSpaceAligned(search_start, window_size, stack.stack_size);
            }
            if (window_start == 0 || window_start + window_size > ChildStackArenaMax) {
                break;
            }
            VAddr map_addr = window_start + window_size - stack.stack_size;
            const KernelError error =
                memory.MapMemory(&map_addr, stack.stack_size, MemoryProt::CpuReadWrite,
                                 MemoryMapFlags::Stack | MemoryMapFlags::Anon, -1, 0, "main stack");
            if (error == KernelError::Ok) {
                stack.stack_start = map_addr;
                stack.user_stack_top = map_addr + stack.stack_size;
                return KernelError::Ok;
            }
            if (error != KernelError::NoMem) {
                stack = {};
                return error;
            }
            search_start = window_start + stack.stack_size;
        }
    }
    stack = {};
    return KernelError::NoMem;
}

KernelError SelfOrbisFixup(const ElfAuxArgs& auxargs, ExecStack& stack) {
    std::array<ElfAuxEntry, AuxVectorEntryCapacity> auxv{};
    size_t count{};
    const auto add = [&](ElfAuxType type, u64 value) {
        if (count == auxv.size()) {
            return false;
        }
        auxv[count++] = {type, value};
        return true;
    };

    if (!add(ElfAuxType::Phdr, auxargs.phdr) || !add(ElfAuxType::Phent, auxargs.phent) ||
        !add(ElfAuxType::Phnum, auxargs.phnum) || !add(ElfAuxType::Pagesz, auxargs.pagesz) ||
        !add(ElfAuxType::Flags, auxargs.flags) || !add(ElfAuxType::Entry, auxargs.entry) ||
        !add(ElfAuxType::Base, auxargs.base)) {
        return KernelError::TooBig;
    }
    if (stack.exec_path != 0 && !add(ElfAuxType::Execpath, stack.exec_path)) {
        return KernelError::TooBig;
    }
    if (!add(ElfAuxType::Osreldate, auxargs.osreldate) ||
        (stack.canary != 0 &&
         (!add(ElfAuxType::Canary, stack.canary) || !add(ElfAuxType::Canarylen, 64))) ||
        !add(ElfAuxType::Ncpus, 8) ||
        (stack.page_sizes != 0 && (!add(ElfAuxType::Pagesizes, stack.page_sizes) ||
                                   !add(ElfAuxType::Pagesizeslen, 3 * sizeof(u64)))) ||
        !add(ElfAuxType::Stackprot, stack.stack_protection) || !add(ElfAuxType::Null, 0)) {
        return KernelError::TooBig;
    }

    const VAddr auxv_addr = stack.argv + (stack.argc + stack.envc + 2) * sizeof(u64);
    std::memcpy(reinterpret_cast<void*>(auxv_addr), auxv.data(), count * sizeof(ElfAuxEntry));
    stack.stack_base = stack.argv - sizeof(u64);
    *reinterpret_cast<u64*>(stack.stack_base) = stack.argc;
    return KernelError::Ok;
}

} // namespace Core
