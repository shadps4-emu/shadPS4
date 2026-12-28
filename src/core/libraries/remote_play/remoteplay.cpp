// SPDX-FileCopyrightText: Copyright 2024 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "remoteplay.h"

#include "common/logging/log.h"
#include "core/libraries/error_codes.h"
#include "core/libraries/libs.h"

namespace Libraries::Remoteplay {

int PS4_SYSV_ABI sceRemoteplayApprove() {
    LOG_ERROR(Lib_Remoteplay, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceRemoteplayChangeEnterKey() {
    LOG_ERROR(Lib_Remoteplay, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceRemoteplayClearAllRegistData() {
    LOG_ERROR(Lib_Remoteplay, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceRemoteplayClearConnectHistory() {
    LOG_ERROR(Lib_Remoteplay, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceRemoteplayConfirmDeviceRegist() {
    LOG_ERROR(Lib_Remoteplay, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceRemoteplayDisconnect() {
    LOG_ERROR(Lib_Remoteplay, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceRemoteplayGeneratePinCode() {
    LOG_ERROR(Lib_Remoteplay, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceRemoteplayGetApMode() {
    LOG_ERROR(Lib_Remoteplay, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceRemoteplayGetConnectHistory() {
    LOG_ERROR(Lib_Remoteplay, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceRemoteplayGetConnectionStatus(
    Libraries::UserService::OrbisUserServiceUserId userId, int* pStatus) {
    *pStatus = ORBIS_REMOTEPLAY_CONNECTION_STATUS_DISCONNECT;
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceRemoteplayGetConnectUserId() {
    LOG_ERROR(Lib_Remoteplay, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceRemoteplayGetMbusDeviceInfo() {
    LOG_ERROR(Lib_Remoteplay, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceRemoteplayGetOperationStatus() {
    LOG_ERROR(Lib_Remoteplay, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceRemoteplayGetRemoteplayStatus() {
    LOG_ERROR(Lib_Remoteplay, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceRemoteplayGetRpMode() {
    LOG_ERROR(Lib_Remoteplay, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceRemoteplayImeClose() {
    LOG_ERROR(Lib_Remoteplay, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceRemoteplayImeFilterResult() {
    LOG_ERROR(Lib_Remoteplay, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceRemoteplayImeGetEvent(void* pEvent) {
    if (!pEvent) {
        return ORBIS_REMOTEPLAY_ERROR_INVALID_ARGUMENT;
    }
    return ORBIS_REMOTEPLAY_ERROR_NO_EVENT;
}

int PS4_SYSV_ABI sceRemoteplayImeNotify() {
    LOG_ERROR(Lib_Remoteplay, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceRemoteplayImeNotifyEventResult() {
    LOG_ERROR(Lib_Remoteplay, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceRemoteplayImeOpen() {
    LOG_ERROR(Lib_Remoteplay, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceRemoteplayImeSetCaret() {
    LOG_ERROR(Lib_Remoteplay, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceRemoteplayImeSetText() {
    LOG_ERROR(Lib_Remoteplay, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceRemoteplayInitialize() {
    LOG_ERROR(Lib_Remoteplay, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceRemoteplayIsRemoteOskReady(bool* isReady) {
    if (!isReady) {
        return ORBIS_REMOTEPLAY_ERROR_INVALID_ARGUMENT;
    }
    *isReady = false;
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceRemoteplayIsRemotePlaying() {
    LOG_ERROR(Lib_Remoteplay, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceRemoteplayNotifyMbusDeviceRegistComplete() {
    LOG_ERROR(Lib_Remoteplay, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceRemoteplayNotifyNpPushWakeup() {
    LOG_ERROR(Lib_Remoteplay, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceRemoteplayNotifyPinCodeError() {
    LOG_ERROR(Lib_Remoteplay, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceRemoteplayNotifyUserDelete() {
    LOG_ERROR(Lib_Remoteplay, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceRemoteplayPrintAllRegistData() {
    LOG_ERROR(Lib_Remoteplay, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceRemoteplayProhibit() {
    LOG_ERROR(Lib_Remoteplay, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceRemoteplayProhibitStreaming() {
    LOG_ERROR(Lib_Remoteplay, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceRemoteplayServerLock() {
    LOG_ERROR(Lib_Remoteplay, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceRemoteplayServerUnLock() {
    LOG_ERROR(Lib_Remoteplay, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceRemoteplaySetApMode() {
    LOG_ERROR(Lib_Remoteplay, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceRemoteplaySetLogLevel() {
    LOG_ERROR(Lib_Remoteplay, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceRemoteplaySetProhibition() {
    LOG_ERROR(Lib_Remoteplay, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceRemoteplaySetProhibitionForVsh() {
    LOG_ERROR(Lib_Remoteplay, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceRemoteplaySetRpMode() {
    LOG_ERROR(Lib_Remoteplay, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceRemoteplayTerminate() {
    LOG_ERROR(Lib_Remoteplay, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI Func_1D5EE365ED5FADB3() {
    LOG_ERROR(Lib_Remoteplay, "(STUBBED) called");
    return ORBIS_OK;
}

void RegisterLib(HleModuleDefinition& module) {
    auto& lib = module.AddLibrary("libSceRemoteplay", 1, "libSceRemoteplay");
    lib.Export<&sceRemoteplayApprove>("xQeIryTX7dY");
    lib.Export<&sceRemoteplayChangeEnterKey>("IYZ+Mu+8tPo");
    lib.Export<&sceRemoteplayClearAllRegistData>("ZYUsJtcAnqA");
    lib.Export<&sceRemoteplayClearConnectHistory>("cCheyCbF7qw");
    lib.Export<&sceRemoteplayConfirmDeviceRegist>("tPYT-kGbZh8");
    lib.Export<&sceRemoteplayDisconnect>("6Lg4BNleJWc");
    lib.Export<&sceRemoteplayGeneratePinCode>("j98LdSGy4eY");
    lib.Export<&sceRemoteplayGetApMode>("L+cL-M-DP3w");
    lib.Export<&sceRemoteplayGetConnectHistory>("g4K51cY+PEw");
    lib.Export<&sceRemoteplayGetConnectionStatus>("g3PNjYKWqnQ");
    lib.Export<&sceRemoteplayGetConnectUserId>("3eBNV9A0BUM");
    lib.Export<&sceRemoteplayGetMbusDeviceInfo>("ufesWMVX6iU");
    lib.Export<&sceRemoteplayGetOperationStatus>("DxU4JGh4S2k");
    lib.Export<&sceRemoteplayGetRemoteplayStatus>("n5OxFJEvPlc");
    lib.Export<&sceRemoteplayGetRpMode>("Cekhs6LSHC0");
    lib.Export<&sceRemoteplayImeClose>("ig1ocbR7Ptw");
    lib.Export<&sceRemoteplayImeFilterResult>("gV9-8cJPM3I");
    lib.Export<&sceRemoteplayImeGetEvent>("cMk57DZXe6c");
    lib.Export<&sceRemoteplayImeNotify>("-gwkQpOCl68");
    lib.Export<&sceRemoteplayImeNotifyEventResult>("58v9tSlRxc8");
    lib.Export<&sceRemoteplayImeOpen>("C3r2zT5ebMg");
    lib.Export<&sceRemoteplayImeSetCaret>("oB730zwoz0s");
    lib.Export<&sceRemoteplayImeSetText>("rOTg1Nljp8w");
    lib.Export<&sceRemoteplayInitialize>("k1SwgkMSOM8");
    lib.Export<&sceRemoteplayIsRemoteOskReady>("R8RZC1ZIkzU");
    lib.Export<&sceRemoteplayIsRemotePlaying>("uYhiELUtLgA");
    lib.Export<&sceRemoteplayNotifyMbusDeviceRegistComplete>("d-BBSEq1nfc");
    lib.Export<&sceRemoteplayNotifyNpPushWakeup>("Yytq7NE38R8");
    lib.Export<&sceRemoteplayNotifyPinCodeError>("Wg-w8xjMZA4");
    lib.Export<&sceRemoteplayNotifyUserDelete>("yheulqylKwI");
    lib.Export<&sceRemoteplayPrintAllRegistData>("t5ZvUiZ1hpE");
    lib.Export<&sceRemoteplayProhibit>("mrNh78tBpmg");
    lib.Export<&sceRemoteplayProhibitStreaming>("7QLrixwVHcU");
    lib.Export<&sceRemoteplayServerLock>("-ThIlThsN80");
    lib.Export<&sceRemoteplayServerUnLock>("0Z-Pm5rZJOI");
    lib.Export<&sceRemoteplaySetApMode>("xSrhtSLIjOc");
    lib.Export<&sceRemoteplaySetLogLevel>("5-2agAeaE+c");
    lib.Export<&sceRemoteplaySetProhibition>("Rf0XMVR7xPw");
    lib.Export<&sceRemoteplaySetProhibitionForVsh>("n4l3FTZtNQM");
    lib.Export<&sceRemoteplaySetRpMode>("-BPcEQ1w8xc");
    lib.Export<&sceRemoteplayTerminate>("BOwybKVa3Do");
    lib.Export<&Func_1D5EE365ED5FADB3>("HV7jZe1frbM");
};

} // namespace Libraries::Remoteplay