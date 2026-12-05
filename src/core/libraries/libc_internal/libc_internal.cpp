// SPDX-FileCopyrightText: Copyright 2024 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "core/libraries/libc_internal/libkernel_imports.h"
#include "core/libraries/libs.h"
#include "libc_internal.h"
#include "libc_internal_ctype.h"
#include "libc_internal_io.h"
#include "libc_internal_math.h"
#include "libc_internal_memory.h"
#include "libc_internal_str.h"
#include "libc_internal_threads.h"

namespace Libraries::LibcInternal {

const LibkernelImports* g_libkernel{};

void RegisterLib(HleModuleDefinition& module) {
    g_libkernel = &module.AddImports<LibkernelImports>("libkernel", "libkernel", 1);
    RegisterlibSceLibcInternalCtype(module);
    RegisterlibSceLibcInternalMath(module);
    RegisterlibSceLibcInternalStr(module);
    RegisterlibSceLibcInternalMemory(module);
    RegisterlibSceLibcInternalIo(module);
    RegisterlibSceLibcInternalThreads(module);
}

} // namespace Libraries::LibcInternal
