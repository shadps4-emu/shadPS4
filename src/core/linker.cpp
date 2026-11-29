// SPDX-FileCopyrightText: Copyright 2025-2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <filesystem>
#include "common/arch.h"
#include "common/assert.h"
#include "common/elf_info.h"
#include "common/logging/log.h"
#include "common/path_util.h"
#include "common/thread.h"
#include "core/emulator_settings.h"
#include "core/libraries/kernel/kernel.h"
#include "core/libraries/kernel/memory.h"
#include "core/libraries/libc_internal/libc_internal.h"
#include "core/libraries/sysmodule/sysmodule.h"
#include "core/linker.h"
#include "core/memory/kernel.h"
#include "ipc/ipc.h"

#ifndef _WIN32
#include <signal.h>
#endif

namespace Core {

static PS4_SYSV_ABI void ProgramExitFunc() {
    LOG_ERROR(Core_Linker, "Exit function called");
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

Linker::Linker() : memory{Memory::Instance()} {
    memory->GetDynlib().SetHleSymbols(&m_hle_symbols);
}

Linker::~Linker() = default;

void Linker::SetHeapAPI(void* func[]) {
    memory->GetDynlib().SetHeapAPI(reinterpret_cast<AppHeapAPI>(func));
}

void Linker::LoadLibcInternal() {
    auto& dynlib = memory->GetDynlib();
    for (const s32 handle : dynlib.GetModuleOrder()) {
        auto* module = dynlib.GetModule(handle);
        if (module && module->name.contains("libSceLibcInternal")) {
            module->Start(0, nullptr, nullptr);
        }
    }
}

void Linker::Execute(const std::vector<std::string>& args) {
    if (EmulatorSettings.IsDebugDump()) {
        DebugDump();
    }

    auto& dynlib = memory->GetDynlib();
    Module* module = dynlib.GetModule(0);
    const size_t static_tls_size = module->tls.image_size;
    module->tls.offset = static_tls_size;
    dynlib.SetStaticTlsSize(static_tls_size);

    const auto& libc_internal_path =
        EmulatorSettings.GetSysModulesDir() / "libSceLibcInternal.sprx";
    bool has_libcinternal = false;
    if (std::filesystem::exists(libc_internal_path)) {
        dynlib.LoadModule(libc_internal_path, true);
        has_libcinternal = true;
    } else {
        LOG_INFO(Core_Linker, "Can't Load libSceLibcInternal.sprx switching to HLE");
        Libraries::LibcInternal::RegisterLib(&GetHLESymbols());
    }

    dynlib.RelocateAllImports();

    static PS4_SYSV_ABI s32 (*malloc_init)() = nullptr;
    static PS4_SYSV_ABI void (*sceLibcInternalMemoryMutexEnable)() = nullptr;

    if (has_libcinternal) {
        for (const s32 handle : dynlib.GetModuleOrder()) {
            const auto* mod = dynlib.GetModule(handle);
            if (mod && mod->name.contains("libSceLibcInternal.sprx")) {
                malloc_init = reinterpret_cast<PS4_SYSV_ABI s32 (*)()>(
                    const_cast<Module*>(mod)->FindByName("_malloc_init"));
                sceLibcInternalMemoryMutexEnable = reinterpret_cast<PS4_SYSV_ABI void (*)()>(
                    const_cast<Module*>(mod)->FindByName("sceLibcInternalMemoryMutexEnable"));
                break;
            }
        }
    }

    u64 fmem_size = ORBIS_KERNEL_FLEXIBLE_MEMORY_SIZE;
    bool use_extended_mem1 = true, use_extended_mem2 = true;

    const auto* proc_param = dynlib.GetProcParam();
    ASSERT(proc_param);

    OrbisKernelMemParam mem_param{};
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

    memory->SetupMemoryRegions(fmem_size, use_extended_mem1, use_extended_mem2);

    main_thread.Run([this, module, &args, has_libcinternal](std::stop_token) {
        Common::SetCurrentThreadName("Game:Main");

#ifndef _WIN32
        sigset_t emptyset;
        sigemptyset(&emptyset);
        pthread_sigmask(SIG_SETMASK, &emptyset, nullptr);
#endif
        if (auto& ipc = IPC::Instance()) {
            ipc.WaitForStart();
        }

        if (has_libcinternal) {
            LoadLibcInternal();

            if (malloc_init && sceLibcInternalMemoryMutexEnable) {
                s32 ret = malloc_init();
                ASSERT_MSG(ret == 0, "malloc_init failed");
                sceLibcInternalMemoryMutexEnable();
            }
        }

        Libraries::SysModule::sceSysmodulePreloadModuleForLibkernel();

        auto& dynlib = memory->GetDynlib();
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
                if (dynlib.LoadAndStartModule(entry.path(), 0, nullptr, nullptr) == -1) {
                    LOG_ERROR(Core_Linker, "Failed to load custom module: {}",
                              fmt::UTF(entry.path().u8string()));
                }
            }
        }

        PAddr phys_addr{};
        s32 result = Libraries::Kernel::sceKernelAllocateDirectMemory(
            0, Libraries::Kernel::sceKernelGetDirectMemorySize(), 0x10000, 0x10000, 3, &phys_addr);
        if (result == 0) {
            VAddr addr = 0xfe0000000;
            result = Libraries::Kernel::sceKernelMapNamedDirectMemory(
                &addr, 0x10000, 0x13, 0, phys_addr, 0x10000, "SceGnmDriver");
        }
        ASSERT_MSG(result == 0, "Unable to emulate libSceGnmDriver initialization");

        EntryParams& params = Libraries::Kernel::entry_params;
        constexpr int MaxArgs = 33;
        params.argc = std::min<int>(args.size(), MaxArgs);
        for (int i = 0; i < params.argc; i++) {
            params.argv[i] = args[i].c_str();
        }
        // Provide empty envp followed by AT_PAGESZ (6) and AT_SECURE (23) auxv entries.
        int tail = params.argc;
        params.argv[tail++] = nullptr;
        params.argv[tail++] = nullptr;
        params.argv[tail++] = reinterpret_cast<const char*>(uintptr_t{6});
        params.argv[tail++] = reinterpret_cast<const char*>(uintptr_t{0x4000});
        params.argv[tail++] = reinterpret_cast<const char*>(uintptr_t{23});
        params.argv[tail++] = reinterpret_cast<const char*>(uintptr_t{1});
        params.argv[tail++] = nullptr;
        params.argv[tail++] = nullptr;

        params.entry_addr = module->GetEntryAddress();
        RunMainEntry(&params);
    });
}

void Linker::DebugDump() {
    const auto& log_dir = Common::FS::GetUserPath(Common::FS::PathType::LogDir);
    const std::filesystem::path debug(log_dir / "debugdump");
    std::filesystem::create_directory(debug);
    auto& dynlib = memory->GetDynlib();
    for (const s32 handle : dynlib.GetModuleOrder()) {
        Module* module = dynlib.GetModule(handle);
        if (!module) {
            continue;
        }
        auto& elf = module->elf;
        const std::filesystem::path filepath(debug / module->file.stem());
        std::filesystem::create_directory(filepath);
        module->import_sym.DebugDump(filepath / "imports.txt");
        module->export_sym.DebugDump(filepath / "exports.txt");
        if (elf.IsSelfFile()) {
            elf.SelfHeaderDebugDump(filepath / "selfHeader.txt");
            elf.SelfSegHeaderDebugDump(filepath / "selfSegHeaders.txt");
        }
        elf.ElfHeaderDebugDump(filepath / "elfHeader.txt");
        elf.PHeaderDebugDump(filepath / "elfPHeaders.txt");
    }
}

} // namespace Core
