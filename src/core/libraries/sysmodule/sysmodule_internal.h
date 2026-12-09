// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include "common/types.h"
#include "core/libraries/kernel/process.h"

namespace Libraries::SysModule {

extern bool g_need_scelibc, g_need_fios2;

s32 GetModule(s32 id, s32* handle);
bool ShouldHideName(const char* module_name);
bool IsDebugModule(s32 id);
u32 ValidateModuleId(s32 id);
s32 LoadModuleInternal(s32 index, s32 argc, const void* argv, s32* res_out);
s32 LoadModule(s32 id, s32 argc, const void* argv, s32* res_out);
s32 UnloadModule(s32 id, s32 argc, const void* argv, s32* res_out, bool is_internal);
s32 PreloadModulesForLibkernel();

} // namespace Libraries::SysModule
