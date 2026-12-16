// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include "core/libraries/kernel/kernel.h"
#include "core/libraries/kernel/process.h"
#include "core/libraries/libs.h"
#include "core/libraries/rtc/rtc.h"

namespace Libraries::Ime {

struct LibkernelImports {
    Symbol<&Kernel::sceKernelGetCompiledSdkVersion, "WB66evu8bsU"> sceKernelGetCompiledSdkVersion;
    Symbol<&Kernel::sceKernelGetSystemSwVersion, "Mv1zUObHvXI"> sceKernelGetSystemSwVersion;
};

struct RtcImports {
    Symbol<&Rtc::sceRtcGetCurrentTick, "18B2NS1y9UU"> sceRtcGetCurrentTick;
};

const LibkernelImports* Libkernel();

} // namespace Libraries::Ime
