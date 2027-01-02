// SPDX-FileCopyrightText: Copyright 2025-2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <array>
#include <cstring>
#include <mutex>
#include <string_view>

#include "common/elf_info.h"
#include "common/logging/log.h"
#include "core/kernel/process.h"
#include "core/libraries/error_codes.h"
#include "core/libraries/kernel/kernel.h"
#include "core/libraries/kernel/orbis_error.h"
#include "core/libraries/kernel/process.h"
#include "core/libraries/libs.h"
#include "core/libraries/sysmodule/libkernel_imports.h"
#include "core/libraries/sysmodule/sysmodule.h"
#include "core/libraries/sysmodule/sysmodule_error.h"
#include "core/libraries/sysmodule/sysmodule_internal.h"

namespace Libraries::SysModule {

const LibkernelImports* g_libkernel{};

s32 PS4_SYSV_ABI sceSysmoduleGetModuleHandleInternal(OrbisSysModuleInternal id, s32* handle) {
    LOG_INFO(Lib_SysModule, "called");
    if ((id & 0x7fffffff) == 0) {
        return ORBIS_SYSMODULE_ERROR_INVALID_VALUE;
    }

    std::scoped_lock lk{Core::CurProc().sysmodules_call_mutex};
    return GetModule(id, handle);
}

s32 PS4_SYSV_ABI sceSysmoduleGetModuleInfoForUnwind(VAddr addr, s32 flags,
                                                    Kernel::OrbisModuleInfoForUnwind* info) {
    LOG_TRACE(Lib_SysModule, "sceSysmoduleGetModuleInfoForUnwind called");
    s32 res = g_libkernel->sceKernelGetModuleInfoForUnwind(addr, flags, info);
    if (res != ORBIS_OK) {
        return res;
    }

    if (ShouldHideName(info->name.data())) {
        std::ranges::fill(info->name, '\0');
    }
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceSysmoduleIsCalledFromSysModule(VAddr addr) {
    LOG_TRACE(Lib_SysModule, "called, addr = {:#x}", addr);
    std::scoped_lock lk{Core::CurProc().sysmodules_call_mutex};
    return IsCalledFromSysModule(addr) ? 1 : 0;
}

s32 PS4_SYSV_ABI sceSysmoduleIsCameraPreloaded() {
    LOG_TRACE(Lib_SysModule, "called");
    s32 sdk_ver = 0;
    Kernel::sceKernelGetCompiledSdkVersion(&sdk_ver);

    const s32 pid = Core::CurProc().pid;
    Kernel::OrbisKernelAppInfo app_info{};
    if (Kernel::sceKernelGetAppInfo(pid, &app_info) == ORBIS_OK &&
        static_cast<u32>(sdk_ver) >= Common::ElfInfo::FW_250 &&
        static_cast<s64>(app_info.preload_prx_flags) < 0) {
        return static_cast<s32>((app_info.preload_prx_flags >> 14) & 1);
    }

    Kernel::AuthInfoData auth_info{};
    if (Kernel::get_authinfo(pid, &auth_info) == ORBIS_OK && ((auth_info.caps[0] >> 62) & 1) != 0) {
        return 0;
    }

    auto& proc = Core::CurProc();
    const auto* exe = proc.p_dynlib.libprogram;
    if (exe != nullptr) {
        static constexpr std::array<std::string_view, 5> CompilerModules{
            "MonoCompiler.elf",    "orbis-jsc-compiler.self", "ccWriter",
            "JavaJitCompiler.elf", "ps2-emu-compiler.self",
        };
        if (std::ranges::contains(CompilerModules, std::string_view{exe->info.name.data()})) {
            return 0;
        }
    }

    VAddr param_addr{};
    u64 param_size{};
    const auto* param =
        (Core::SysDynlibGetProcParam(proc, &param_addr, &param_size) == Core::KernelError::Ok &&
         param_addr != 0)
            ? reinterpret_cast<const Core::OrbisProcParam*>(param_addr)
            : nullptr;
    if (param != nullptr && param->size >= 0x40 && param->process_name != nullptr &&
        std::strncmp(param->process_name, "SceSpZeroConf", 0x100) == 0) {
        return 0;
    }

    return 1;
}

s32 PS4_SYSV_ABI sceSysmoduleIsLoaded(OrbisSysModule id) {
    if (id == 0) {
        return ORBIS_SYSMODULE_ERROR_INVALID_VALUE;
    }

    std::scoped_lock lk{Core::CurProc().sysmodules_call_mutex};
    return GetModule(id, nullptr);
}

s32 PS4_SYSV_ABI sceSysmoduleIsLoadedInternal(OrbisSysModuleInternal id) {
    if ((id & 0x7fffffff) == 0) {
        return ORBIS_SYSMODULE_ERROR_INVALID_VALUE;
    }

    std::scoped_lock lk{Core::CurProc().sysmodules_call_mutex};
    return GetModule(id, nullptr);
}

s32 PS4_SYSV_ABI sceSysmoduleLoadModule(OrbisSysModule id) {
    LOG_INFO(Lib_SysModule, "called, id = {:#x}", id);
    s32 result = ValidateModuleId(id);
    if (result < ORBIS_OK) {
        return result;
    }

    // Only locks for internal loadModule call.
    {
        std::scoped_lock lk{Core::CurProc().sysmodules_call_mutex};
        result = LoadModule(id, 0, nullptr, nullptr);
    }

    if (result == ORBIS_KERNEL_ERROR_ESTART) {
        s32 sdk_ver = 0;
        result = g_libkernel->sceKernelGetCompiledSdkVersion(&sdk_ver);
        if (sdk_ver < Common::ElfInfo::FW_1150 || result != ORBIS_OK) {
            return ORBIS_KERNEL_ERROR_EINVAL;
        } else {
            return ORBIS_KERNEL_ERROR_ESTART;
        }
    }

    // The real library has some weird workaround for CUSA01478 and CUSA01495 here.
    // Unless this is proven necessary, I don't plan to handle this.
    return result;
}

s32 PS4_SYSV_ABI sceSysmoduleLoadModuleByNameInternal(const char* module_name, u64 args,
                                                      const void* argp, u32 flags, s32* pRes) {
    LOG_INFO(Lib_SysModule, "called, name = {}", module_name ? module_name : "<null>");
    if (module_name == nullptr) {
        return ORBIS_KERNEL_ERROR_EINVAL;
    }
    return LoadModuleByNameInternal(module_name, args, argp, flags, pRes);
}

s32 PS4_SYSV_ABI sceSysmoduleLoadModuleInternal(OrbisSysModuleInternal id) {
    LOG_INFO(Lib_SysModule, "called, id = {:#x}", id);
    s32 result = ValidateModuleId(id);
    if (result < ORBIS_OK) {
        return result;
    }

    // This specific module ID is loaded unlocked.
    if (id == 0x80000039) {
        return LoadModule(id, 0, nullptr, nullptr);
    }
    std::scoped_lock lk{Core::CurProc().sysmodules_call_mutex};
    return LoadModule(id, 0, nullptr, nullptr);
}

s32 PS4_SYSV_ABI sceSysmoduleLoadModuleInternalWithArg(OrbisSysModuleInternal id, s32 argc,
                                                       const void* argv, u64 unk, s32* res_out) {
    LOG_INFO(Lib_SysModule, "called, id = {:#x}", id);
    s32 result = ValidateModuleId(id);
    if (result < ORBIS_OK) {
        return result;
    }

    if (unk != 0) {
        return ORBIS_SYSMODULE_ERROR_INVALID_VALUE;
    }

    std::scoped_lock lk{Core::CurProc().sysmodules_call_mutex};
    return LoadModule(id, argc, argv, res_out);
}

s32 PS4_SYSV_ABI sceSysmoduleMapLibcForLibkernel() {
    LOG_ERROR(Lib_SysModule, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceSysmodulePreloadModuleForLibkernel() {
    LOG_DEBUG(Lib_SysModule, "called");
    return PreloadModulesForLibkernel();
}

s32 PS4_SYSV_ABI sceSysmoduleUnloadModule(OrbisSysModule id) {
    LOG_INFO(Lib_SysModule, "called, id = {:#x}", id);
    if (id == 0) {
        return ORBIS_SYSMODULE_ERROR_INVALID_VALUE;
    }

    std::scoped_lock lk{Core::CurProc().sysmodules_call_mutex};
    return UnloadModule(id, 0, nullptr, nullptr, false);
}

s32 PS4_SYSV_ABI sceSysmoduleUnloadModuleByNameInternal(s32 handle, u64 args, const void* argp,
                                                        u32 flags, s32* pRes) {
    LOG_INFO(Lib_SysModule, "called, handle = {:#x}", handle);
    return Kernel::sceKernelStopUnloadModule(handle, args, argp, flags, nullptr, pRes);
}

s32 PS4_SYSV_ABI sceSysmoduleUnloadModuleInternal(OrbisSysModuleInternal id) {
    LOG_INFO(Lib_SysModule, "called, id = {:#x}", id);
    if ((id & 0x7fffffff) == 0) {
        return ORBIS_SYSMODULE_ERROR_INVALID_VALUE;
    }
    // This specific module ID is unloaded unlocked.
    if (id == 0x80000039) {
        return UnloadModule(id, 0, nullptr, nullptr, true);
    }

    std::scoped_lock lk{Core::CurProc().sysmodules_call_mutex};
    return UnloadModule(id, 0, nullptr, nullptr, true);
}

s32 PS4_SYSV_ABI sceSysmoduleUnloadModuleInternalWithArg(OrbisSysModuleInternal id, s32 argc,
                                                         const void* argv, u32 flags,
                                                         s32* res_out) {
    LOG_INFO(Lib_SysModule, "called, id = {:#x}, flags = {:#x}", id, flags);
    if ((id & 0x7fffffff) == 0 || flags != 0) {
        return ORBIS_SYSMODULE_ERROR_INVALID_VALUE;
    }

    std::scoped_lock lk{Core::CurProc().sysmodules_call_mutex};
    return UnloadModule(id, argc, argv, res_out, true);
}

void RegisterLib(HleModuleDefinition& module) {
    g_libkernel = &module.AddImports<LibkernelImports>("libkernel", "libkernel", 1);

    auto& lib = module.AddLibrary("libSceSysmodule", 1, "libSceSysmodule");
    lib.Export<&sceSysmoduleGetModuleHandleInternal>("D8cuU4d72xM");
    lib.Export<&sceSysmoduleGetModuleInfoForUnwind>("4fU5yvOkVG4");
    lib.Export<&sceSysmoduleIsCalledFromSysModule>("ctfO7dQ7geg");
    lib.Export<&sceSysmoduleIsCameraPreloaded>("no6T3EfiS3E");
    lib.Export<&sceSysmoduleIsLoaded>("fMP5NHUOaMk");
    lib.Export<&sceSysmoduleIsLoadedInternal>("ynFKQ5bfGks");
    lib.Export<&sceSysmoduleLoadModule>("g8cM39EUZ6o");
    lib.Export<&sceSysmoduleLoadModuleByNameInternal>("CU8m+Qs+HN4");
    lib.Export<&sceSysmoduleLoadModuleInternal>("39iV5E1HoCk");
    lib.Export<&sceSysmoduleLoadModuleInternalWithArg>("hHrGoGoNf+s");
    lib.Export<&sceSysmoduleMapLibcForLibkernel>("lZ6RvVl0vo0");
    lib.Export<&sceSysmodulePreloadModuleForLibkernel>("DOO+zuW1lrE");
    lib.Export<&sceSysmoduleUnloadModule>("eR2bZFAAU0Q");
    lib.Export<&sceSysmoduleUnloadModuleByNameInternal>("vpTHmA6Knvg");
    lib.Export<&sceSysmoduleUnloadModuleInternal>("vXZhrtJxkGc");
    lib.Export<&sceSysmoduleUnloadModuleInternalWithArg>("aKa6YfBKZs4");
};

} // namespace Libraries::SysModule
