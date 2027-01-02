// SPDX-FileCopyrightText: Copyright 2024-2027 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "common/logging.h"
#include "core/libraries/error_codes.h"
#include "core/libraries/kernel/posix_error.h"
#include "core/libraries/libs.h"
#include "core/libraries/ulobjmgr/ulobjmgr.h"

namespace Libraries::Ulobjmgr {

s32 PS4_SYSV_ABI _sceUlobjmgrRegisterObject(u64 arg0, s32 arg1, u32* arg2) {
    if (arg0 == 0 || arg1 == 0 || arg2 == nullptr) {
        return POSIX_EINVAL;
    }
    *arg2 = 0;
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI _sceUlobjmgrUnregisterObject(u32 arg0) {
    if (arg0 >= 0x4000) {
        return POSIX_EINVAL;
    }
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI Func_1D9F50D9CFB8054E() {
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI Func_4B07893BBB77A649(u64 arg0) {
    if (arg0 == 0) {
        return POSIX_EINVAL;
    }
    return ORBIS_OK;
}

void RegisterLib(HleModuleDefinition& module) {
    auto& lib = module.AddLibrary("ulobjmgr", 1, "ulobjmgr");
    lib.Export<&_sceUlobjmgrRegisterObject>("BG26hBGiNlw");
    lib.Export<&_sceUlobjmgrUnregisterObject>("Smf+fUNblPc");
    lib.Export<&Func_1D9F50D9CFB8054E>("HZ9Q2c+4BU4");
    lib.Export<&Func_4B07893BBB77A649>("SweJO7t3pkk");
};

} // namespace Libraries::Ulobjmgr
