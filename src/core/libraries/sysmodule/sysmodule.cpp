// SPDX-FileCopyrightText: Copyright 2025-2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <mutex>
#include "core/libraries/sysmodule/libkernel_imports.h"

#include "common/elf_info.h"
#include "common/logging/log.h"
#include "core/kernel/dynlib.h"
#include "core/libraries/error_codes.h"
#include "core/libraries/kernel/orbis_error.h"
#include "core/libraries/kernel/process.h"
#include "core/libraries/libs.h"
#include "core/libraries/sysmodule/sysmodule.h"
#include "core/libraries/sysmodule/sysmodule_error.h"
#include "core/libraries/sysmodule/sysmodule_internal.h"

namespace Libraries::SysModule {

const LibkernelImports* g_libkernel{};

static std::mutex g_mutex{};

s32 PS4_SYSV_ABI sceSysmoduleGetModuleHandleInternal(OrbisSysModuleInternal id, s32* handle) {
    LOG_INFO(Lib_SysModule, "called");
    if ((id & 0x7fffffff) == 0) {
        return ORBIS_SYSMODULE_ERROR_INVALID_VALUE;
    }

    std::scoped_lock lk{g_mutex};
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

s32 PS4_SYSV_ABI sceSysmoduleIsCalledFromSysModule() {
    LOG_ERROR(Lib_SysModule, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceSysmoduleIsCameraPreloaded() {
    LOG_ERROR(Lib_SysModule, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceSysmoduleIsLoaded(OrbisSysModule id) {
    if (id == 0) {
        return ORBIS_SYSMODULE_ERROR_INVALID_VALUE;
    }

    std::scoped_lock lk{g_mutex};
    return GetModule(id, nullptr);
}

s32 PS4_SYSV_ABI sceSysmoduleIsLoadedInternal(OrbisSysModuleInternal id) {
    if ((id & 0x7fffffff) == 0) {
        return ORBIS_SYSMODULE_ERROR_INVALID_VALUE;
    }

    std::scoped_lock lk{g_mutex};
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
        std::scoped_lock lk{g_mutex};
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

s32 PS4_SYSV_ABI sceSysmoduleLoadModuleByNameInternal() {
    LOG_ERROR(Lib_SysModule, "(STUBBED) called");
    return ORBIS_OK;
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
    std::scoped_lock lk{g_mutex};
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

    std::scoped_lock lk{g_mutex};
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

    std::scoped_lock lk{g_mutex};
    return UnloadModule(id, 0, nullptr, nullptr, false);
}

s32 PS4_SYSV_ABI sceSysmoduleUnloadModuleByNameInternal() {
    LOG_ERROR(Lib_SysModule, "(STUBBED) called");
    return ORBIS_OK;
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
    std::scoped_lock lk{g_mutex};
    return UnloadModule(id, 0, nullptr, nullptr, true);
}

s32 PS4_SYSV_ABI sceSysmoduleUnloadModuleInternalWithArg(OrbisSysModuleInternal id, s32 argc,
                                                         const void* argv, u64 unk, s32* res_out) {
    LOG_INFO(Lib_SysModule, "called, id = {:#x}", id);
    s32 result = ValidateModuleId(id);
    if (result < ORBIS_OK) {
        return result;
    }

    if (unk != 0) {
        return ORBIS_SYSMODULE_ERROR_INVALID_VALUE;
    }

    std::scoped_lock lk{g_mutex};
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
