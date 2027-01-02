// SPDX-FileCopyrightText: Copyright 2026-2027 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <mutex>
#include "common/logging.h"
#include "core/libraries/error_codes.h"
#include "core/libraries/libs.h"
#include "core/libraries/np/np_error.h"
#include "core/libraries/np/np_partner.h"
#include "core/libraries/system/userservice.h"

namespace Libraries::Np::NpPartner {

static bool g_library_init = false;
std::mutex g_library_mutex{};

s32 PS4_SYSV_ABI sceNpEAAccessTerminate() {
    LOG_ERROR(Lib_NpPartner, "(STUBBED) called");
    if (!g_library_init) {
        return ORBIS_NP_EA_ACCESS_ERROR_NOT_INITIALIZED;
    }
    std::scoped_lock lk{g_library_mutex};
    g_library_init = false;
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNpHasEAAccessSubscriptionAbortRequest() {
    LOG_ERROR(Lib_NpPartner, "(STUBBED) called");
    if (!g_library_init) {
        return ORBIS_NP_EA_ACCESS_ERROR_NOT_INITIALIZED;
    }
    // Request logic is unimplemented, so this does nothing.
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNpEAAccessInitialize() {
    LOG_ERROR(Lib_NpPartner, "(STUBBED) called");
    g_library_init = true;
    // Also retrieves and sends compiled SDK version to server.
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNpHasEAAccessSubscription(UserService::OrbisUserServiceUserId user_id,
                                              bool* result) {
    LOG_ERROR(Lib_NpPartner, "(STUBBED) called");
    if (!g_library_init) {
        return ORBIS_NP_EA_ACCESS_ERROR_NOT_INITIALIZED;
    }
    if (result == nullptr) {
        return ORBIS_NP_EA_ACCESS_ERROR_PARAMETER;
    }
    std::scoped_lock lk{g_library_mutex};
    // In the real library, this creates and sends a request that checks for EA subscription,
    // then waits for the request to return a response, and returns that response.
    // NP signed out likely returns an error, but I haven't figured out the error code yet.
    // For now, stub having no subscription.
    *result = false;
    return ORBIS_OK;
}

void RegisterLib(HleModuleDefinition& module) {
    auto& lib = module.AddLibrary("libSceNpPartner001", 1, "libSceNpPartner001");
    lib.Export<&sceNpEAAccessTerminate>("pMxXhNozUX8");
    lib.Export<&sceNpHasEAAccessSubscriptionAbortRequest>("pQfYTZHznMc");
    lib.Export<&sceNpEAAccessInitialize>("7CxI50-xlCk");
    lib.Export<&sceNpHasEAAccessSubscription>("+OnbUs1CV0M");
};

} // namespace Libraries::Np::NpPartner