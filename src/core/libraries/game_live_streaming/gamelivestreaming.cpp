// SPDX-FileCopyrightText: Copyright 2024-2027 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "gamelivestreaming.h"

#include "common/logging.h"
#include "core/libraries/error_codes.h"
#include "core/libraries/libs.h"

namespace Libraries::GameLiveStreaming {

int PS4_SYSV_ABI sceGameLiveStreamingStartDebugBroadcast() {
    LOG_ERROR(Lib_GameLiveStreaming, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceGameLiveStreamingStopDebugBroadcast() {
    LOG_ERROR(Lib_GameLiveStreaming, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceGameLiveStreamingApplySocialFeedbackMessageFilter() {
    LOG_ERROR(Lib_GameLiveStreaming, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceGameLiveStreamingCheckCallback() {
    LOG_ERROR(Lib_GameLiveStreaming, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceGameLiveStreamingClearPresetSocialFeedbackCommands() {
    LOG_ERROR(Lib_GameLiveStreaming, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceGameLiveStreamingClearSocialFeedbackMessages() {
    LOG_ERROR(Lib_GameLiveStreaming, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceGameLiveStreamingClearSpoilerTag() {
    LOG_ERROR(Lib_GameLiveStreaming, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceGameLiveStreamingEnableLiveStreaming() {
    LOG_ERROR(Lib_GameLiveStreaming, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceGameLiveStreamingEnableSocialFeedback() {
    LOG_ERROR(Lib_GameLiveStreaming, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceGameLiveStreamingGetCurrentBroadcastScreenLayout() {
    LOG_ERROR(Lib_GameLiveStreaming, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceGameLiveStreamingGetCurrentStatus(OrbisGameLiveStreamingStatus* status) {
    memset(status, 0, sizeof(*status));
    status->isOnAir = false;
    LOG_DEBUG(Lib_GameLiveStreaming, "(STUBBED) called userid = {}", status->userId);
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceGameLiveStreamingGetCurrentStatus2() {
    LOG_ERROR(Lib_GameLiveStreaming, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceGameLiveStreamingGetProgramInfo() {
    LOG_ERROR(Lib_GameLiveStreaming, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceGameLiveStreamingGetSocialFeedbackMessages() {
    LOG_ERROR(Lib_GameLiveStreaming, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceGameLiveStreamingGetSocialFeedbackMessagesCount() {
    LOG_ERROR(Lib_GameLiveStreaming, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceGameLiveStreamingInitialize() {
    LOG_ERROR(Lib_GameLiveStreaming, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceGameLiveStreamingLaunchLiveViewer() {
    LOG_ERROR(Lib_GameLiveStreaming, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceGameLiveStreamingLaunchLiveViewerA() {
    LOG_ERROR(Lib_GameLiveStreaming, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceGameLiveStreamingPermitLiveStreaming() {
    LOG_ERROR(Lib_GameLiveStreaming, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceGameLiveStreamingPermitServerSideRecording() {
    LOG_ERROR(Lib_GameLiveStreaming, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceGameLiveStreamingPostSocialMessage() {
    LOG_ERROR(Lib_GameLiveStreaming, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceGameLiveStreamingRegisterCallback() {
    LOG_ERROR(Lib_GameLiveStreaming, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceGameLiveStreamingScreenCloseSeparateMode() {
    LOG_ERROR(Lib_GameLiveStreaming, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceGameLiveStreamingScreenConfigureSeparateMode() {
    LOG_ERROR(Lib_GameLiveStreaming, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceGameLiveStreamingScreenInitialize() {
    LOG_ERROR(Lib_GameLiveStreaming, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceGameLiveStreamingScreenInitializeSeparateModeParameter() {
    LOG_ERROR(Lib_GameLiveStreaming, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceGameLiveStreamingScreenOpenSeparateMode() {
    LOG_ERROR(Lib_GameLiveStreaming, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceGameLiveStreamingScreenSetMode() {
    LOG_ERROR(Lib_GameLiveStreaming, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceGameLiveStreamingScreenTerminate() {
    LOG_ERROR(Lib_GameLiveStreaming, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceGameLiveStreamingSetCameraFrameSetting() {
    LOG_ERROR(Lib_GameLiveStreaming, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceGameLiveStreamingSetDefaultServiceProviderPermission() {
    LOG_ERROR(Lib_GameLiveStreaming, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceGameLiveStreamingSetGuardAreas() {
    LOG_ERROR(Lib_GameLiveStreaming, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceGameLiveStreamingSetInvitationSessionId() {
    LOG_ERROR(Lib_GameLiveStreaming, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceGameLiveStreamingSetLinkCommentPreset() {
    LOG_ERROR(Lib_GameLiveStreaming, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceGameLiveStreamingSetMaxBitrate() {
    LOG_ERROR(Lib_GameLiveStreaming, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceGameLiveStreamingSetMetadata() {
    LOG_ERROR(Lib_GameLiveStreaming, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceGameLiveStreamingSetPresetSocialFeedbackCommands() {
    LOG_ERROR(Lib_GameLiveStreaming, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceGameLiveStreamingSetPresetSocialFeedbackCommandsDescription() {
    LOG_ERROR(Lib_GameLiveStreaming, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceGameLiveStreamingSetServiceProviderPermission() {
    LOG_ERROR(Lib_GameLiveStreaming, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceGameLiveStreamingSetSpoilerTag() {
    LOG_ERROR(Lib_GameLiveStreaming, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceGameLiveStreamingSetStandbyScreenResource() {
    LOG_ERROR(Lib_GameLiveStreaming, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceGameLiveStreamingStartGenerateStandbyScreenResource() {
    LOG_ERROR(Lib_GameLiveStreaming, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceGameLiveStreamingStartSocialFeedbackMessageFiltering() {
    LOG_ERROR(Lib_GameLiveStreaming, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceGameLiveStreamingStopGenerateStandbyScreenResource() {
    LOG_ERROR(Lib_GameLiveStreaming, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceGameLiveStreamingStopSocialFeedbackMessageFiltering() {
    LOG_ERROR(Lib_GameLiveStreaming, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceGameLiveStreamingTerminate() {
    LOG_ERROR(Lib_GameLiveStreaming, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceGameLiveStreamingUnregisterCallback() {
    LOG_ERROR(Lib_GameLiveStreaming, "(STUBBED) called");
    return ORBIS_OK;
}

void RegisterLib(HleModuleDefinition& module) {
    auto& lib_debug =
        module.AddLibrary("libSceGameLiveStreaming_debug", 1, "libSceGameLiveStreaming");
    lib_debug.Export<&sceGameLiveStreamingStartDebugBroadcast>("caqgDl+V9qA");
    lib_debug.Export<&sceGameLiveStreamingStopDebugBroadcast>("0i8Lrllxwow");

    auto& lib = module.AddLibrary("libSceGameLiveStreaming", 1, "libSceGameLiveStreaming");
    lib.Export<&sceGameLiveStreamingApplySocialFeedbackMessageFilter>("NqkTzemliC0");
    lib.Export<&sceGameLiveStreamingCheckCallback>("PC4jq87+YQI");
    lib.Export<&sceGameLiveStreamingClearPresetSocialFeedbackCommands>("FcHBfHjFXkA");
    lib.Export<&sceGameLiveStreamingClearSocialFeedbackMessages>("lZ2Sd0uEvpo");
    lib.Export<&sceGameLiveStreamingClearSpoilerTag>("6c2zGtThFww");
    lib.Export<&sceGameLiveStreamingEnableLiveStreaming>("dWM80AX39o4");
    lib.Export<&sceGameLiveStreamingEnableSocialFeedback>("wBOQWjbWMfU");
    lib.Export<&sceGameLiveStreamingGetCurrentBroadcastScreenLayout>("aRSQNqbats4");
    lib.Export<&sceGameLiveStreamingGetCurrentStatus>("CoPMx369EqM");
    lib.Export<&sceGameLiveStreamingGetCurrentStatus2>("lK8dLBNp9OE");
    lib.Export<&sceGameLiveStreamingGetProgramInfo>("OIIm19xu+NM");
    lib.Export<&sceGameLiveStreamingGetSocialFeedbackMessages>("PMx7N4WqNdo");
    lib.Export<&sceGameLiveStreamingGetSocialFeedbackMessagesCount>("yeQKjHETi40");
    lib.Export<&sceGameLiveStreamingInitialize>("kvYEw2lBndk");
    lib.Export<&sceGameLiveStreamingLaunchLiveViewer>("ysWfX5PPbfc");
    lib.Export<&sceGameLiveStreamingLaunchLiveViewerA>("cvRCb7DTAig");
    lib.Export<&sceGameLiveStreamingPermitLiveStreaming>("K0QxEbD7q+c");
    lib.Export<&sceGameLiveStreamingPermitServerSideRecording>("-EHnU68gExU");
    lib.Export<&sceGameLiveStreamingPostSocialMessage>("hggKhPySVgI");
    lib.Export<&sceGameLiveStreamingRegisterCallback>("nFP8qT9YXbo");
    lib.Export<&sceGameLiveStreamingScreenCloseSeparateMode>("b5RaMD2J0So");
    lib.Export<&sceGameLiveStreamingScreenConfigureSeparateMode>("hBdd8n6kuvE");
    lib.Export<&sceGameLiveStreamingScreenInitialize>("uhCmn81s-mU");
    lib.Export<&sceGameLiveStreamingScreenInitializeSeparateModeParameter>("fo5B8RUaBxQ");
    lib.Export<&sceGameLiveStreamingScreenOpenSeparateMode>("iorzW0pKOiA");
    lib.Export<&sceGameLiveStreamingScreenSetMode>("gDSvt78H3Oo");
    lib.Export<&sceGameLiveStreamingScreenTerminate>("HE93dr-5rx4");
    lib.Export<&sceGameLiveStreamingSetCameraFrameSetting>("3PSiwAzFISE");
    lib.Export<&sceGameLiveStreamingSetDefaultServiceProviderPermission>("TwuUzTKKeek");
    lib.Export<&sceGameLiveStreamingSetGuardAreas>("Gw6S4oqlY7E");
    lib.Export<&sceGameLiveStreamingSetInvitationSessionId>("QmQYwQ7OTJI");
    lib.Export<&sceGameLiveStreamingSetLinkCommentPreset>("Sb5bAXyUt5c");
    lib.Export<&sceGameLiveStreamingSetMaxBitrate>("q-kxuaF7URU");
    lib.Export<&sceGameLiveStreamingSetMetadata>("hUY-mSOyGL0");
    lib.Export<&sceGameLiveStreamingSetPresetSocialFeedbackCommands>("ycodiP2I0xo");
    lib.Export<&sceGameLiveStreamingSetPresetSocialFeedbackCommandsDescription>("x6deXUpQbBo");
    lib.Export<&sceGameLiveStreamingSetServiceProviderPermission>("mCoz3k3zPmA");
    lib.Export<&sceGameLiveStreamingSetSpoilerTag>("ZuX+zzz2DkA");
    lib.Export<&sceGameLiveStreamingSetStandbyScreenResource>("MLvYI86FFAo");
    lib.Export<&sceGameLiveStreamingStartGenerateStandbyScreenResource>("y0KkAydy9xE");
    lib.Export<&sceGameLiveStreamingStartSocialFeedbackMessageFiltering>("Y1WxX7dPMCw");
    lib.Export<&sceGameLiveStreamingStopGenerateStandbyScreenResource>("D7dg5QJ4FlE");
    lib.Export<&sceGameLiveStreamingStopSocialFeedbackMessageFiltering>("bYuGUBuIsaY");
    lib.Export<&sceGameLiveStreamingTerminate>("9yK6Fk8mKOQ");
    lib.Export<&sceGameLiveStreamingUnregisterCallback>("5XHaH3kL+bA");

    auto& lib_direct_streaming =
        module.AddLibrary("libSceGameLiveStreaming_direct_streaming", 1, "libSceGameLiveStreaming");
    lib_direct_streaming.Export<&sceGameLiveStreamingStartDebugBroadcast>("caqgDl+V9qA");
    lib_direct_streaming.Export<&sceGameLiveStreamingStopDebugBroadcast>("0i8Lrllxwow");

    auto& lib_compat =
        module.AddLibrary("libSceGameLiveStreamingCompat", 1, "libSceGameLiveStreaming");
    lib_compat.Export<&sceGameLiveStreamingGetCurrentStatus>("CoPMx369EqM");
    lib_compat.Export<&sceGameLiveStreamingLaunchLiveViewer>("ysWfX5PPbfc");
}

} // namespace Libraries::GameLiveStreaming