// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include "core/libraries/kernel/process.h"
#include "core/libraries/libs.h"

namespace Libraries::SysModule {

struct LibkernelImports {
    Symbol<&Kernel::sceKernelGetCompiledSdkVersion, "WB66evu8bsU"> sceKernelGetCompiledSdkVersion;
    Symbol<&Kernel::sceKernelGetModuleInfoForUnwind, "RpQJJVKTiFM"> sceKernelGetModuleInfoForUnwind;
    Symbol<&Kernel::sceKernelIsNeoMode, "WslcK1FQcGI"> sceKernelIsNeoMode;
    Symbol<&Kernel::sceKernelLoadStartModuleForSysmodule, "Gg3+yWL6DWU">
        sceKernelLoadStartModuleForSysmodule;
    Symbol<&Kernel::sceKernelStopUnloadModule, "QKd0qM58Qes"> sceKernelStopUnloadModule;
};

extern const LibkernelImports* g_libkernel;

} // namespace Libraries::SysModule
