// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include "common/types.h"
#include "core/libraries/kernel/process.h"

namespace Libraries::SysModule {

extern bool g_need_scelibc, g_need_fios2;

s32 getModuleHandle(s32 id, s32* handle);
bool isCalledFromSysModule(VAddr addr);
bool shouldHideName(const char* module_name);
bool isDebugModule(s32 id);
u32 validateModuleId(s32 id);
s32 loadModuleInternal(s32 index, s32 argc, const void* argv, s32* res_out);
s32 loadModule(s32 id, s32 argc, const void* argv, s32* res_out);
s32 loadModuleByNameInternal(const char* module_name, u64 args, const void* argp, const void* pOpt,
                             s32* pRes);
s32 unloadModule(s32 id, s32 argc, const void* argv, s32* res_out, bool is_internal);
s32 preloadModulesForLibkernel();

} // namespace Libraries::SysModule
