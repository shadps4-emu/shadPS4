// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include "core/libraries/kernel/memory.h"
#include "core/libraries/kernel/process.h"
#include "core/libraries/libs.h"

namespace Libraries::Np::NpSignaling {

struct LibkernelImports {
    Symbol<&Kernel::sceKernelGetCompiledSdkVersion, "WB66evu8bsU"> sceKernelGetCompiledSdkVersion;
    Symbol<&Kernel::sceKernelMapNamedFlexibleMemory, "mL8NDH86iQI"> sceKernelMapNamedFlexibleMemory;
    Symbol<&Kernel::sceKernelMunmap, "cQke9UuBQOk"> sceKernelMunmap;
};

extern const LibkernelImports* g_libkernel;

} // namespace Libraries::Np::NpSignaling
