// SPDX-FileCopyrightText: Copyright 2024-2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "shareplay.h"

#include <cstring>
#include "common/logging/log.h"
#include "core/libraries/error_codes.h"
#include "core/libraries/libs.h"

namespace Libraries::SharePlay {

int PS4_SYSV_ABI sceSharePlayCrashDaemon() {
    LOG_ERROR(Lib_SharePlay, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSharePlayGetCurrentConnectionInfo(OrbisSharePlayConnectionInfo* pInfo) {
    if (!pInfo) {
        return ORBIS_SHARE_PLAY_ERROR_INVALID_ARGS;
    }
    std::memset(pInfo, 0, sizeof(*pInfo));
    pInfo->status = ORBIS_SHARE_PLAY_CONNECTION_STATUS_DORMANT;
    LOG_DEBUG(Lib_SharePlay, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSharePlayGetCurrentConnectionInfoA(OrbisSharePlayConnectionInfoA* pInfo) {
    if (!pInfo) {
        return ORBIS_SHARE_PLAY_ERROR_INVALID_ARGS;
    }
    std::memset(pInfo, 0, sizeof(*pInfo));
    pInfo->status = ORBIS_SHARE_PLAY_CONNECTION_STATUS_DORMANT;
    LOG_DEBUG(Lib_SharePlay, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSharePlayGetCurrentInfo() {
    LOG_ERROR(Lib_SharePlay, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSharePlayGetEvent() {
    LOG_ERROR(Lib_SharePlay, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSharePlayInitialize() {
    LOG_ERROR(Lib_SharePlay, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSharePlayNotifyDialogOpen() {
    LOG_ERROR(Lib_SharePlay, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSharePlayNotifyForceCloseForCdlg() {
    LOG_ERROR(Lib_SharePlay, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSharePlayNotifyOpenQuickMenu() {
    LOG_ERROR(Lib_SharePlay, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSharePlayResumeScreenForCdlg() {
    LOG_ERROR(Lib_SharePlay, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSharePlayServerLock() {
    LOG_ERROR(Lib_SharePlay, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSharePlayServerUnLock() {
    LOG_ERROR(Lib_SharePlay, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSharePlaySetMode() {
    LOG_ERROR(Lib_SharePlay, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSharePlaySetProhibition() {
    LOG_ERROR(Lib_SharePlay, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSharePlaySetProhibitionModeWithAppId() {
    LOG_ERROR(Lib_SharePlay, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSharePlayStartStandby() {
    LOG_ERROR(Lib_SharePlay, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSharePlayStartStreaming() {
    LOG_ERROR(Lib_SharePlay, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSharePlayStopStandby() {
    LOG_ERROR(Lib_SharePlay, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSharePlayStopStreaming() {
    LOG_ERROR(Lib_SharePlay, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSharePlayTerminate() {
    LOG_ERROR(Lib_SharePlay, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI Func_2E93C0EA6A6B67C4() {
    LOG_ERROR(Lib_SharePlay, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI Func_C1C236728D88E177() {
    LOG_ERROR(Lib_SharePlay, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI Func_E9E80C474781F115() {
    LOG_ERROR(Lib_SharePlay, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI Func_F3DD6199DA15ED44() {
    LOG_ERROR(Lib_SharePlay, "(STUBBED) called");
    return ORBIS_OK;
}

void RegisterLib(HleModuleDefinition& module) {
    auto& lib = module.AddLibrary("libSceSharePlay", 1, "libSceSharePlay");
    lib.Export<&sceSharePlayCrashDaemon>("ggnCfalLU-8");
    lib.Export<&sceSharePlayGetCurrentConnectionInfo>("OOrLKB0bSDs");
    lib.Export<&sceSharePlayGetCurrentConnectionInfoA>("+MCXJlWdi+s");
    lib.Export<&sceSharePlayGetCurrentInfo>("vUMkWXQff3w");
    lib.Export<&sceSharePlayGetEvent>("Md7Mdkr8LBc");
    lib.Export<&sceSharePlayInitialize>("isruqthpYcw");
    lib.Export<&sceSharePlayNotifyDialogOpen>("9zwJpai7jGc");
    lib.Export<&sceSharePlayNotifyForceCloseForCdlg>("VUW2V9cUTP4");
    lib.Export<&sceSharePlayNotifyOpenQuickMenu>("XL0WwUJoQPg");
    lib.Export<&sceSharePlayResumeScreenForCdlg>("6-1fKaa5HlY");
    lib.Export<&sceSharePlayServerLock>("U28jAuLHj6c");
    lib.Export<&sceSharePlayServerUnLock>("3Oaux9ITEtY");
    lib.Export<&sceSharePlaySetMode>("QZy+KmyqKPU");
    lib.Export<&sceSharePlaySetProhibition>("co2NCj--pnc");
    lib.Export<&sceSharePlaySetProhibitionModeWithAppId>("KADsbjNCgPo");
    lib.Export<&sceSharePlayStartStandby>("-F6NddfUsa4");
    lib.Export<&sceSharePlayStartStreaming>("rWVNHNnEx6g");
    lib.Export<&sceSharePlayStopStandby>("zEDkUWLVwFI");
    lib.Export<&sceSharePlayStopStreaming>("aGlema+JxUU");
    lib.Export<&sceSharePlayTerminate>("UaLjloJinow");
    lib.Export<&Func_2E93C0EA6A6B67C4>("LpPA6mprZ8Q");
    lib.Export<&Func_C1C236728D88E177>("wcI2co2I4Xc");
    lib.Export<&Func_E9E80C474781F115>("6egMR0eB8RU");
    lib.Export<&Func_F3DD6199DA15ED44>("891hmdoV7UQ");

    auto& lib_compat = module.AddLibrary("libSceSharePlayCompat", 1, "libSceSharePlay");
    lib_compat.Export<&sceSharePlayGetCurrentConnectionInfo>("OOrLKB0bSDs");
}

} // namespace Libraries::SharePlay