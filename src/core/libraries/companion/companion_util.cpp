// SPDX-FileCopyrightText: Copyright 2025-2027 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "common/logging.h"
#include "companion_error.h"
#include "core/libraries/companion/companion_util.h"
#include "core/libraries/error_codes.h"
#include "core/libraries/libs.h"

namespace Libraries::CompanionUtil {

u32 PS4_SYSV_ABI getEvent(sceCompanionUtilContext* ctx, sceCompanionUtilEvent* outEvent,
                          s32 param_3) {
    if (outEvent == 0) {
        return ORBIS_COMPANION_UTIL_ERROR_INVALID_PARAM;
    }

    if (ctx == nullptr) {
        return ORBIS_COMPANION_UTIL_ERROR_NOT_INITIALIZED;
    }

    uint8_t* base = ctx->blob;
    int flag = *reinterpret_cast<int*>(base + 0x178);
    if (flag == 0) {
        return ORBIS_COMPANION_UTIL_ERROR_NO_EVENT;
    }

    return ORBIS_COMPANION_UTIL_OK;
}

s32 PS4_SYSV_ABI sceCompanionUtilGetEvent(sceCompanionUtilEvent* outEvent) {
    u32 ret = ORBIS_COMPANION_UTIL_ERROR_NO_EVENT;

    LOG_DEBUG(Lib_CompanionUtil, "(STUBBED) called ret: {:#x}", ret);
    return ret;
}

s32 PS4_SYSV_ABI sceCompanionUtilGetRemoteOskEvent() {
    LOG_ERROR(Lib_CompanionUtil, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceCompanionUtilInitialize() {
    LOG_ERROR(Lib_CompanionUtil, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceCompanionUtilOptParamInitialize() {
    LOG_ERROR(Lib_CompanionUtil, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceCompanionUtilTerminate() {
    LOG_ERROR(Lib_CompanionUtil, "(STUBBED) called");
    return ORBIS_OK;
}

void RegisterLib(HleModuleDefinition& module) {
    auto& lib = module.AddLibrary("libSceCompanionUtil", 1, "libSceCompanionUtil");
    lib.Export<&sceCompanionUtilGetEvent>("cE5Msy11WhU");
    lib.Export<&sceCompanionUtilGetRemoteOskEvent>("MaVrz79mT5o");
    lib.Export<&sceCompanionUtilInitialize>("xb1xlIhf0QY");
    lib.Export<&sceCompanionUtilOptParamInitialize>("IPN-FRSrafk");
    lib.Export<&sceCompanionUtilTerminate>("H1fYQd5lFAI");
};

} // namespace Libraries::CompanionUtil