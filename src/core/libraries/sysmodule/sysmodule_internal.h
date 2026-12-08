// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include "common/types.h"
#include "core/libraries/kernel/process.h"

namespace Libraries::SysModule {

s32 GetModule(s32 id, s32* handle);
bool IsCalledFromSysModule(VAddr addr);
bool IsDeferredSystemLleModule(std::string_view module_name);
bool ShouldHideName(const char* module_name);
bool IsDebugModule(s32 id);
u32 ValidateModuleId(s32 id);
s32 LoadModuleInternal(s32 index, s32 argc, const void* argv, s32* res_out);
s32 LoadModule(s32 id, s32 argc, const void* argv, s32* res_out);
s32 LoadModuleByNameInternal(const char* module_name, u64 args, const void* argp, u32 flags,
                             s32* pRes);
s32 UnloadModule(s32 id, s32 argc, const void* argv, s32* res_out, bool is_internal);
s32 PreloadModulesForLibkernel();

} // namespace Libraries::SysModule
