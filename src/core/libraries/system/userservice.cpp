// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <queue>

#include "common/logging/log.h"

#include <core/user_settings.h>
#include <queue>
#include "common/singleton.h"
#include "core/emulator_settings.h"
#include "core/libraries/kernel/regmgr.h"
#include "core/libraries/libs.h"
#include "core/libraries/np/np_handler/np_handler.h"
#include "core/libraries/np/np_manager.h"
#include "core/libraries/system/userservice.h"
#include "core/libraries/system/userservice_error.h"
#include "core/tls.h"
#include "input/controller.h"

namespace Libraries::UserService {

static bool g_shadnet_enabled = false;

int PS4_SYSV_ABI sceUserServiceInitializeForShellCore() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceTerminateForShellCore() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceDestroyUser() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceGetAccessibilityKeyremapData() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceGetAccessibilityKeyremapEnable() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceGetAccessibilityPressAndHoldDelay() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceGetAccessibilityVibration() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceGetAccessibilityZoom() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceGetAccessibilityZoomEnabled() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceGetAccountRemarks() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceGetAgeVerified() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceGetAppearOfflineSetting() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceGetAppSortOrder() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceGetAutoLoginEnabled() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceGetCreatedVersion() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceGetCurrentUserGroupIndex() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceGetDefaultNewUserGroupName() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceUserServiceGetDeletedUserInfo(u32 type, void* out_buf, u64 buf_size,
                                                  u64* out_size) {
    if (out_buf == nullptr || out_size == nullptr) {
        return ORBIS_USER_SERVICE_ERROR_INVALID_ARGUMENT;
    }
    *out_size = 0;
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceGetDiscPlayerFlag() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

std::queue<OrbisUserServiceEvent> user_service_event_queue = {};

struct UserServiceEventCallbackEntry {
    OrbisUserServiceEventCallback func{nullptr};
    void* userdata{nullptr};
};

static std::mutex g_user_service_callbacks_mutex;
static std::vector<UserServiceEventCallbackEntry> g_user_service_callbacks;

void AddUserServiceEvent(const OrbisUserServiceEvent e) {
    LOG_DEBUG(Lib_UserService, "Event added to queue: {} {}", (u8)e.event, e.userId);
    user_service_event_queue.push(e);

    std::vector<UserServiceEventCallbackEntry> callbacks;
    {
        std::scoped_lock lock{g_user_service_callbacks_mutex};
        callbacks = g_user_service_callbacks;
    }
    for (const auto& cb : callbacks) {
        if (cb.func != nullptr) {
            cb.func(&e, cb.userdata);
        }
    }
}

s32 PS4_SYSV_ABI sceUserServiceGetEvent(OrbisUserServiceEvent* event) {
    LOG_TRACE(Lib_UserService, "called");

    if (!user_service_event_queue.empty()) {
        OrbisUserServiceEvent& temp = user_service_event_queue.front();
        event->event = temp.event;
        event->userId = temp.userId;
        user_service_event_queue.pop();
        Libraries::Np::NpManager::NotifyNpStateFromUserServiceEvent(temp.event, temp.userId);
        LOG_INFO(Lib_UserService, "Event processed by the game: {} {}", (u8)temp.event,
                 temp.userId);
        return ORBIS_OK;
    }

    return ORBIS_USER_SERVICE_ERROR_NO_EVENT;
}

int PS4_SYSV_ABI sceUserServiceGetEventCalendarType() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceGetEventFilterTeamEvent() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceGetEventSortEvent() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceGetEventSortTitle() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceGetEventUiFlag() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceGetEventVsh() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceGetFaceRecognitionDeleteCount() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceGetFaceRecognitionRegisterCount() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceGetFileBrowserFilter() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceGetFileBrowserSortContent() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceGetFileBrowserSortTitle() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceGetFileSelectorFilter() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceGetFileSelectorSortContent() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceGetFileSelectorSortTitle() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceUserServiceGetForegroundUser(OrbisUserServiceUserId* user_id) {
    if (user_id == nullptr) {
        return ORBIS_USER_SERVICE_ERROR_INVALID_ARGUMENT;
    }
    *user_id = UserManagement.GetDefaultUser().user_id;
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceGetFriendCustomListLastFocus() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceGetFriendFlag() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceGetGlsAccessTokenNiconicoLive() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceGetGlsAccessTokenTwitch() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceGetGlsAccessTokenUstream() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceGetGlsAnonymousUserId() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceGetGlsBcTags() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceGetGlsBcTitle() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceGetGlsBroadcastChannel() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceGetGlsBroadcastersComment() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceGetGlsBroadcastersCommentColor() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceGetGlsBroadcastService() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceGetGlsBroadcastUiLayout() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceGetGlsCamCrop() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceGetGlsCameraBgFilter() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceGetGlsCameraBrightness() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceGetGlsCameraChromaKeyLevel() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceGetGlsCameraContrast() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceGetGlsCameraDepthLevel() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceGetGlsCameraEdgeLevel() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceGetGlsCameraEffect() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceGetGlsCameraEliminationLevel() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceGetGlsCameraPosition() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceGetGlsCameraReflection() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceGetGlsCameraSize() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceGetGlsCameraTransparency() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceGetGlsCommunityId() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceGetGlsFloatingMessage() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceGetGlsHintFlag() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceGetGlsInitSpectating() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceGetGlsIsCameraHidden() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceGetGlsIsFacebookEnabled() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceGetGlsIsMuteEnabled() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceGetGlsIsRecDisabled() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceGetGlsIsRecievedMessageHidden() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceGetGlsIsTwitterEnabled() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceGetGlsLanguageFilter() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceGetGlsLfpsSortOrder() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceGetGlsLiveQuality() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceGetGlsLiveQuality2() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceGetGlsLiveQuality3() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceGetGlsLiveQuality4() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceGetGlsLiveQuality5() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceGetGlsMessageFilterLevel() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceGetGlsTtsFlags() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceGetGlsTtsPitch() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceGetGlsTtsSpeed() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceGetGlsTtsVolume() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceGetHmuBrightness() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceGetHmuZoom() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceGetHoldAudioOutDevice() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceGetHomeDirectory() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceGetImeAutoCapitalEnabled() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceGetImeInitFlag() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceGetImeInputType() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceGetImeLastUnit() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceGetImePointerMode() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceGetImePredictiveTextEnabled() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceGetImeRunCount() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceUserServiceGetInitialUser(int* user_id) {
    LOG_DEBUG(Lib_UserService, "called");
    if (user_id == nullptr) {
        LOG_ERROR(Lib_UserService, "user_id is null");
        return ORBIS_USER_SERVICE_ERROR_INVALID_ARGUMENT;
    }
    *user_id = UserManagement.GetDefaultUser().user_id;
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceGetIPDLeft() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceGetIPDRight() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceGetIsFakePlus() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceGetIsQuickSignup() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceGetIsRemotePlayAllowed() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceGetJapaneseInputType() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceGetKeyboardType() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceGetKeyRepeatSpeed() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceGetKeyRepeatStartingTime() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceGetKratosPrimaryUser() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceGetLastLoginOrder() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceGetLightBarBaseBrightness() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceGetLoginFlag() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceUserServiceGetLoginUserIdList(OrbisUserServiceLoginUserIdList* userIdList) {
    if (userIdList == nullptr) {
        LOG_ERROR(Lib_UserService, "userIdList is null");
        return ORBIS_USER_SERVICE_ERROR_INVALID_ARGUMENT;
    }

    // Initialize all slots to invalid (-1)
    for (int i = 0; i < ORBIS_USER_SERVICE_MAX_LOGIN_USERS; i++) {
        userIdList->user_id[i] = ORBIS_USER_SERVICE_USER_ID_INVALID;
    }

    auto& user_manager = UserManagement;

    auto logged_in_users = user_manager.GetLoggedInUsers();

    for (int i = 0; i < ORBIS_USER_SERVICE_MAX_LOGIN_USERS; i++) {
        s32 id =
            logged_in_users[i] ? logged_in_users[i]->user_id : ORBIS_USER_SERVICE_USER_ID_INVALID;
        userIdList->user_id[i] = id;
        LOG_DEBUG(Lib_UserService, "Slot {}: User ID {} (port {})", i, id,
                  logged_in_users[i] ? logged_in_users[i]->player_index : -1);
    }
    return ORBIS_OK;
}
int PS4_SYSV_ABI sceUserServiceGetMicLevel() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceGetMouseHandType() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceGetMousePointerSpeed() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceGetNotificationBehavior() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceGetNotificationSettings() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceGetNpAccountId() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceGetNpAccountUpgradeFlag() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceGetNpAge() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceGetNpAuthErrorFlag() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceGetNpCountryCode() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceGetNpDateOfBirth() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceGetNpEnv() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceGetNpLanguageCode() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceGetNpLanguageCode2() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceGetNpLoginId() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceGetNpMAccountId() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceGetNpNpId() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceGetNpOfflineAccountAdult() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceGetNpOfflineAccountId() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceGetNpOnlineId() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceGetNpSubAccount() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceGetPadSpeakerVolume() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceGetParentalBdAge() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceGetParentalBrowser() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceGetParentalDvd() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceGetParentalDvdRegion() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceGetParentalGame() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceGetParentalGameAgeLevel() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceGetParentalMorpheus() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceGetPartyMuteList() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceGetPartyMuteListA() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceGetPartySettingFlags() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceGetPasscode() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceGetPbtcAdditionalTime() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceGetPbtcFlag() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceGetPbtcFridayDuration() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceGetPbtcFridayHoursEnd() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceGetPbtcFridayHoursStart() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceGetPbtcMode() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceGetPbtcMondayDuration() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceGetPbtcMondayHoursEnd() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceGetPbtcMondayHoursStart() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceGetPbtcPlayTime() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceGetPbtcPlayTimeLastUpdated() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceGetPbtcSaturdayDuration() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceGetPbtcSaturdayHoursEnd() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceGetPbtcSaturdayHoursStart() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceGetPbtcSundayDuration() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceGetPbtcSundayHoursEnd() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceGetPbtcSundayHoursStart() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceGetPbtcThursdayDuration() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceGetPbtcThursdayHoursEnd() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceGetPbtcThursdayHoursStart() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceGetPbtcTuesdayDuration() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceGetPbtcTuesdayHoursEnd() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceGetPbtcTuesdayHoursStart() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceGetPbtcTzOffset() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceGetPbtcWednesdayDuration() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceGetPbtcWednesdayHoursEnd() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceGetPbtcWednesdayHoursStart() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceGetPlayTogetherFlags() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceGetPsnPasswordForDebug() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI
sceUserServiceGetRegisteredHomeUserIdList(OrbisUserServiceRegisteredHomeUserIdList* user_id_list) {
    if (user_id_list == nullptr) {
        return ORBIS_USER_SERVICE_ERROR_INVALID_ARGUMENT;
    }
    for (int i = 0; i < ORBIS_USER_SERVICE_MAX_REGISTER_HOME_USERS; ++i) {
        user_id_list->userId[i] = ORBIS_USER_SERVICE_USER_ID_INVALID;
    }
    const auto& users = UserManagement.GetUsers().user;
    for (size_t i = 0; i < users.size() && i < ORBIS_USER_SERVICE_MAX_REGISTER_HOME_USERS; ++i) {
        user_id_list->userId[i] = users[i].user_id;
    }
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI
sceUserServiceGetRegisteredUserIdList(OrbisUserServiceRegisteredUserIdList* user_id_list) {
    if (user_id_list == nullptr) {
        return ORBIS_USER_SERVICE_ERROR_INVALID_ARGUMENT;
    }
    for (int i = 0; i < ORBIS_USER_SERVICE_MAX_REGISTER_USERS; ++i) {
        user_id_list->userId[i] = ORBIS_USER_SERVICE_USER_ID_INVALID;
    }
    const auto& users = UserManagement.GetUsers().user;
    for (size_t i = 0; i < users.size() && i < ORBIS_USER_SERVICE_MAX_REGISTER_USERS; ++i) {
        user_id_list->userId[i] = users[i].user_id;
    }
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceGetSaveDataAutoUpload() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceGetSaveDataSort() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceGetSaveDataTutorialFlag() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceGetSecureHomeDirectory() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceGetShareButtonAssign() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceGetShareDailymotionAccessToken() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceGetShareDailymotionRefreshToken() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceGetSharePlayFlags() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceGetSharePlayFramerateHost() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceGetSharePlayResolutionHost() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceGetShareStatus() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceGetShareStatus2() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceGetSystemLoggerHashedAccountId() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceGetSystemLoggerHashedAccountIdClockType() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceGetSystemLoggerHashedAccountIdParam() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceGetSystemLoggerHashedAccountIdTtl() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceGetTeamShowAboutTeam() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

namespace {

constexpr u32 RegOpSetInt = 1;
constexpr u32 RegOpGetInt = 2;
constexpr u32 RegOpSetStr = 3;
constexpr u32 RegOpGetStr = 4;

constexpr u32 RegKeyUserIdBase = 0x07800100;
constexpr u32 RegKeyThemeBase = 0x0780dc00;
constexpr std::size_t MaxThemeEntitlementIdSize = 0x25;
constexpr std::size_t MaxThemeGetEntitlementSize = 0x400;

std::optional<u32> FindThemeUserSlot(OrbisUserServiceUserId user_id) {
    if (user_id == ORBIS_USER_SERVICE_USER_ID_INVALID) {
        return std::nullopt;
    }
    for (u32 slot = 0; slot < ORBIS_USER_SERVICE_MAX_REGISTER_USERS; ++slot) {
        s32 res = 0;
        s32 reg_uid = -1;
        Libraries::Kernel::__sys_regmgr_call(RegOpGetInt, RegKeyUserIdBase + (slot << 16), &res,
                                             &reg_uid, sizeof(reg_uid));
        if (res == ORBIS_OK && reg_uid == user_id) {
            return slot;
        }
    }
    const auto& users = UserManagement.GetUsers().user;
    for (u32 slot = 0; slot < users.size() && slot < ORBIS_USER_SERVICE_MAX_REGISTER_USERS;
         ++slot) {
        if (users[slot].user_id == user_id) {
            return slot;
        }
    }
    return std::nullopt;
}

u32 ThemeRegKey(u32 slot, u32 field_offset) {
    return RegKeyThemeBase + (slot << 16) + field_offset;
}

template <typename T>
s32 GetThemeInt(OrbisUserServiceUserId user_id, u32 field_offset, T* value) {
    if (value == nullptr || user_id == ORBIS_USER_SERVICE_USER_ID_INVALID) {
        return ORBIS_USER_SERVICE_ERROR_INVALID_ARGUMENT;
    }
    const auto slot = FindThemeUserSlot(user_id);
    if (!slot) {
        return ORBIS_USER_SERVICE_ERROR_NOT_LOGGED_IN;
    }
    s32 res = 0;
    s32 raw = 0;
    Libraries::Kernel::__sys_regmgr_call(RegOpGetInt, ThemeRegKey(*slot, field_offset), &res, &raw,
                                         sizeof(raw));
    if (res != ORBIS_OK) {
        return res;
    }
    *value = static_cast<T>(raw);
    return ORBIS_OK;
}

template <typename T>
s32 SetThemeInt(OrbisUserServiceUserId user_id, u32 field_offset, T value) {
    if (user_id == ORBIS_USER_SERVICE_USER_ID_INVALID) {
        return ORBIS_USER_SERVICE_ERROR_INVALID_ARGUMENT;
    }
    const auto slot = FindThemeUserSlot(user_id);
    if (!slot) {
        return ORBIS_USER_SERVICE_ERROR_NOT_LOGGED_IN;
    }
    s32 res = 0;
    s32 raw = static_cast<s32>(value);
    Libraries::Kernel::__sys_regmgr_call(RegOpSetInt, ThemeRegKey(*slot, field_offset), &res, &raw,
                                         sizeof(raw));
    return res;
}

} // namespace

s32 PS4_SYSV_ABI sceUserServiceGetThemeBgImageDimmer(OrbisUserServiceUserId user_id, s32* value) {
    return GetThemeInt(user_id, 6, value);
}

s32 PS4_SYSV_ABI sceUserServiceGetThemeBgImageWaveColor(OrbisUserServiceUserId user_id,
                                                        u32* value) {
    return GetThemeInt(user_id, 5, value);
}

s32 PS4_SYSV_ABI sceUserServiceGetThemeBgImageZoom(OrbisUserServiceUserId user_id, s32* value) {
    return GetThemeInt(user_id, 7, value);
}

s32 PS4_SYSV_ABI sceUserServiceGetThemeEntitlementId(OrbisUserServiceUserId user_id,
                                                     char* entitlement_id, std::size_t size) {
    if (entitlement_id == nullptr || size == 0 || user_id == ORBIS_USER_SERVICE_USER_ID_INVALID) {
        return ORBIS_USER_SERVICE_ERROR_INVALID_ARGUMENT;
    }
    const auto slot = FindThemeUserSlot(user_id);
    if (!slot) {
        entitlement_id[0] = '\0';
        return ORBIS_USER_SERVICE_ERROR_NOT_LOGGED_IN;
    }
    s32 res = 0;
    const std::size_t max_len = std::min(size, MaxThemeGetEntitlementSize);
    Libraries::Kernel::__sys_regmgr_call(RegOpGetStr, ThemeRegKey(*slot, 1), &res, entitlement_id,
                                         max_len);
    if (res != ORBIS_OK) {
        entitlement_id[0] = '\0';
        return res;
    }
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceUserServiceGetThemeHomeShareOwner(OrbisUserServiceUserId user_id, s32* value) {
    return GetThemeInt(user_id, 3, value);
}

s32 PS4_SYSV_ABI sceUserServiceGetThemeTextShadow(OrbisUserServiceUserId user_id, s32* value) {
    return GetThemeInt(user_id, 4, value);
}

s32 PS4_SYSV_ABI sceUserServiceGetThemeWaveColor(OrbisUserServiceUserId user_id, u32* value) {
    return GetThemeInt(user_id, 2, value);
}

int PS4_SYSV_ABI sceUserServiceGetTopMenuLimitItem() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceGetTopMenuNotificationFlag() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceGetTopMenuTutorialFlag() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceGetTraditionalChineseInputType() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceUserServiceGetUserColor(int user_id, OrbisUserServiceUserColor* color) {
    LOG_DEBUG(Lib_UserService, "called user_id = {}", user_id);
    if (color == nullptr) {
        LOG_ERROR(Lib_UserService, "color is null");
        return ORBIS_USER_SERVICE_ERROR_INVALID_ARGUMENT;
    }
    const auto* user = UserManagement.GetUserByID(user_id);
    if (user == nullptr) {
        LOG_ERROR(Lib_UserService, "No user found for user_id = {}", user_id);
        return ORBIS_USER_SERVICE_ERROR_NOT_LOGGED_IN;
    }
    s32 color_idx = static_cast<s32>(user->user_color) - 1;
    if (color_idx < 0 || color_idx > 3) {
        color_idx = std::clamp(user->player_index - 1, 0, 3);
    }
    *color = static_cast<OrbisUserServiceUserColor>(color_idx);
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceGetUserGroupName() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceGetUserGroupNameList() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceGetUserGroupNum() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceUserServiceGetUserName(int user_id, char* user_name, std::size_t size) {
    LOG_DEBUG(Lib_UserService, "called user_id = {}, size = {} ", user_id, size);
    if (user_id == ORBIS_USER_SERVICE_USER_ID_INVALID) {
        LOG_ERROR(Lib_UserService, "invalid user_id");
        return ORBIS_USER_SERVICE_ERROR_INVALID_ARGUMENT;
    }
    if (user_name == nullptr) {
        LOG_ERROR(Lib_UserService, "user_name is null");
        return ORBIS_USER_SERVICE_ERROR_INVALID_ARGUMENT;
    }

    std::string name = "shadPS4";
    auto const* u = UserManagement.GetUserByID(user_id);
    if (u != nullptr) {
        name = u->user_name;
    } else {
        LOG_ERROR(Lib_UserService, "No user found");
    }
    // once signed in shadnet onlineid is set as username
    if (g_shadnet_enabled && Libraries::Np::NpHandler::GetInstance().IsPsnSignedIn(user_id)) {
        const auto np_id = Libraries::Np::NpHandler::GetInstance().GetNpId(user_id);
        const std::size_t handle_len = strnlen(np_id.handle.data, sizeof(np_id.handle.data));
        if (handle_len > 0) {
            name.assign(np_id.handle.data, handle_len);
        }
    }

    if (size < name.length() + 1) {
        LOG_ERROR(Lib_UserService, "buffer is too short");
        return ORBIS_USER_SERVICE_ERROR_BUFFER_TOO_SHORT;
    }
    snprintf(user_name, size, "%s", name.c_str());
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceGetUserStatus() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceGetVibrationEnabled() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceGetVoiceRecognitionLastUsedOsk() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceGetVoiceRecognitionTutorialState() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceGetVolumeForController() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceGetVolumeForGenericUSB() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceGetVolumeForMorpheusSidetone() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceGetVolumeForSidetone() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceUserServiceInitialize(const OrbisUserServiceInitializeParams* initParams) {
    LOG_WARNING(Lib_UserService, "(dummy) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceInitialize2() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceIsGuestUser() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceIsKratosPrimaryUser() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceIsKratosUser() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceIsLoggedIn() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceIsLoggedInWithoutLock() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceIsSharePlayClientUser() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceIsUserStorageAccountBound() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceLogin() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceLogout() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceRegisterEventCallback(OrbisUserServiceEventCallback callback,
                                                     void* userdata) {
    if (callback == nullptr) {
        LOG_WARNING(Lib_UserService, "called with NULL callback");
        return ORBIS_OK;
    }

    {
        std::scoped_lock lock{g_user_service_callbacks_mutex};
        for (const auto& entry : g_user_service_callbacks) {
            if (entry.func == callback && entry.userdata == userdata) {
                return ORBIS_OK;
            }
        }
        g_user_service_callbacks.push_back({callback, userdata});
    }

    LOG_INFO(Lib_UserService, "called callback={:p}, userdata={}",
             reinterpret_cast<const void*>(callback), userdata);
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceSetAccessibilityKeyremapData() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceSetAccessibilityKeyremapEnable() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceSetAccessibilityZoom() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceSetAccountRemarks() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceSetAgeVerified() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceSetAppearOfflineSetting() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceSetAppSortOrder() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceSetAutoLoginEnabled() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceSetCreatedVersion() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceSetDiscPlayerFlag() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceSetEventCalendarType() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceSetEventFilterTeamEvent() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceSetEventSortEvent() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceSetEventSortTitle() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceSetEventUiFlag() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceSetFaceRecognitionDeleteCount() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceSetFaceRecognitionRegisterCount() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceSetFileBrowserFilter() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceSetFileBrowserSortContent() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceSetFileBrowserSortTitle() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceSetFileSelectorFilter() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceSetFileSelectorSortContent() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceSetFileSelectorSortTitle() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceSetForegroundUser() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceSetFriendCustomListLastFocus() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceSetFriendFlag() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceSetGlsAccessTokenNiconicoLive() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceSetGlsAccessTokenTwitch() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceSetGlsAccessTokenUstream() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceSetGlsAnonymousUserId() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceSetGlsBcTags() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceSetGlsBcTitle() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceSetGlsBroadcastChannel() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceSetGlsBroadcastersComment() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceSetGlsBroadcastersCommentColor() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceSetGlsBroadcastService() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceSetGlsBroadcastUiLayout() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceSetGlsCamCrop() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceSetGlsCameraBgFilter() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceSetGlsCameraBrightness() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceSetGlsCameraChromaKeyLevel() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceSetGlsCameraContrast() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceSetGlsCameraDepthLevel() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceSetGlsCameraEdgeLevel() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceSetGlsCameraEffect() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceSetGlsCameraEliminationLevel() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceSetGlsCameraPosition() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceSetGlsCameraReflection() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceSetGlsCameraSize() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceSetGlsCameraTransparency() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceSetGlsCommunityId() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceSetGlsFloatingMessage() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceSetGlsHintFlag() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceSetGlsInitSpectating() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceSetGlsIsCameraHidden() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceSetGlsIsFacebookEnabled() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceSetGlsIsMuteEnabled() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceSetGlsIsRecDisabled() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceSetGlsIsRecievedMessageHidden() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceSetGlsIsTwitterEnabled() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceSetGlsLanguageFilter() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceSetGlsLfpsSortOrder() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceSetGlsLiveQuality() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceSetGlsLiveQuality2() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceSetGlsLiveQuality3() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceSetGlsLiveQuality4() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceSetGlsLiveQuality5() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceSetGlsMessageFilterLevel() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceSetGlsTtsFlags() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceSetGlsTtsPitch() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceSetGlsTtsSpeed() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceSetGlsTtsVolume() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceSetHmuBrightness() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceSetHmuZoom() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceSetHoldAudioOutDevice() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceSetImeAutoCapitalEnabled() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceSetImeInitFlag() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceSetImeInputType() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceSetImeLastUnit() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceSetImePointerMode() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceSetImePredictiveTextEnabled() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceSetImeRunCount() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceSetIPDLeft() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceSetIPDRight() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceSetIsFakePlus() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceSetIsQuickSignup() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceSetIsRemotePlayAllowed() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceSetJapaneseInputType() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceSetKeyboardType() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceSetKeyRepeatSpeed() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceSetKeyRepeatStartingTime() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceSetLightBarBaseBrightness() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceSetLoginFlag() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceSetMicLevel() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceSetMouseHandType() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceSetMousePointerSpeed() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceSetNotificationBehavior() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceSetNotificationSettings() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceSetNpAccountUpgradeFlag() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceSetNpAge() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceSetNpAuthErrorFlag() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceSetNpCountryCode() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceSetNpDateOfBirth() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceSetNpEnv() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceSetNpLanguageCode() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceSetNpLanguageCode2() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceSetNpLoginId() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceSetNpMAccountId() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceSetNpNpId() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceSetNpOfflineAccountAdult() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceSetNpOnlineId() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceSetNpSubAccount() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceSetPadSpeakerVolume() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceSetParentalBdAge() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceSetParentalBrowser() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceSetParentalDvd() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceSetParentalDvdRegion() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceSetParentalGame() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceSetParentalGameAgeLevel() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceSetParentalMorpheus() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceSetPartyMuteList() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceSetPartyMuteListA() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceSetPartySettingFlags() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceSetPasscode() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceSetPbtcAdditionalTime() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceSetPbtcFlag() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceSetPbtcFridayDuration() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceSetPbtcFridayHoursEnd() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceSetPbtcFridayHoursStart() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceSetPbtcMode() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceSetPbtcMondayDuration() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceSetPbtcMondayHoursEnd() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceSetPbtcMondayHoursStart() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceSetPbtcPlayTime() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceSetPbtcPlayTimeLastUpdated() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceSetPbtcSaturdayDuration() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceSetPbtcSaturdayHoursEnd() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceSetPbtcSaturdayHoursStart() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceSetPbtcSundayDuration() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceSetPbtcSundayHoursEnd() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceSetPbtcSundayHoursStart() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceSetPbtcThursdayDuration() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceSetPbtcThursdayHoursEnd() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceSetPbtcThursdayHoursStart() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceSetPbtcTuesdayDuration() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceSetPbtcTuesdayHoursEnd() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceSetPbtcTuesdayHoursStart() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceSetPbtcTzOffset() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceSetPbtcWednesdayDuration() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceSetPbtcWednesdayHoursEnd() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceSetPbtcWednesdayHoursStart() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceSetPlayTogetherFlags() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceSetPsnPasswordForDebug() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceSetSaveDataAutoUpload() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceSetSaveDataSort() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceSetSaveDataTutorialFlag() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceSetShareButtonAssign() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceSetShareDailymotionAccessToken() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceSetShareDailymotionRefreshToken() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceSetSharePlayFlags() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceSetSharePlayFramerateHost() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceSetSharePlayResolutionHost() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceSetShareStatus() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceSetShareStatus2() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceSetSystemLoggerHashedAccountId() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceSetSystemLoggerHashedAccountIdClockType() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceSetSystemLoggerHashedAccountIdParam() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceSetSystemLoggerHashedAccountIdTtl() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceSetTeamShowAboutTeam() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceUserServiceSetThemeBgImageDimmer(OrbisUserServiceUserId user_id, s32 value) {
    return SetThemeInt(user_id, 6, value);
}

s32 PS4_SYSV_ABI sceUserServiceSetThemeBgImageWaveColor(OrbisUserServiceUserId user_id, u32 value) {
    return SetThemeInt(user_id, 5, value);
}

s32 PS4_SYSV_ABI sceUserServiceSetThemeBgImageZoom(OrbisUserServiceUserId user_id, s32 value) {
    return SetThemeInt(user_id, 7, value);
}

s32 PS4_SYSV_ABI sceUserServiceSetThemeEntitlementId(OrbisUserServiceUserId user_id,
                                                     const char* entitlement_id) {
    if (entitlement_id == nullptr || user_id == ORBIS_USER_SERVICE_USER_ID_INVALID) {
        return ORBIS_USER_SERVICE_ERROR_INVALID_ARGUMENT;
    }
    const std::size_t len = strnlen(entitlement_id, MaxThemeEntitlementIdSize);
    if (len >= MaxThemeEntitlementIdSize) {
        return ORBIS_USER_SERVICE_ERROR_INVALID_ARGUMENT;
    }
    const auto slot = FindThemeUserSlot(user_id);
    if (!slot) {
        return ORBIS_USER_SERVICE_ERROR_NOT_LOGGED_IN;
    }
    s32 res = 0;
    std::array<char, MaxThemeEntitlementIdSize> buf{};
    std::memcpy(buf.data(), entitlement_id, len);
    Libraries::Kernel::__sys_regmgr_call(RegOpSetStr, ThemeRegKey(*slot, 1), &res, buf.data(),
                                         MaxThemeEntitlementIdSize);
    return res;
}

s32 PS4_SYSV_ABI sceUserServiceSetThemeHomeShareOwner(OrbisUserServiceUserId user_id, s32 value) {
    return SetThemeInt(user_id, 3, value);
}

s32 PS4_SYSV_ABI sceUserServiceSetThemeTextShadow(OrbisUserServiceUserId user_id, s32 value) {
    return SetThemeInt(user_id, 4, value);
}

s32 PS4_SYSV_ABI sceUserServiceSetThemeWaveColor(OrbisUserServiceUserId user_id, u32 value) {
    return SetThemeInt(user_id, 2, value);
}

int PS4_SYSV_ABI sceUserServiceSetTopMenuLimitItem() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceSetTopMenuNotificationFlag() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceSetTopMenuTutorialFlag() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceSetTraditionalChineseInputType() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceSetUserGroupIndex() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceSetUserGroupName() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceSetUserName() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceSetUserStatus() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceSetVibrationEnabled() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceSetVoiceRecognitionLastUsedOsk() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceSetVoiceRecognitionTutorialState() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceSetVolumeForController() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceSetVolumeForGenericUSB() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceSetVolumeForMorpheusSidetone() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceSetVolumeForSidetone() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceTerminate() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceUserServiceUnregisterEventCallback(OrbisUserServiceEventCallback callback,
                                                       void* userdata) {
    if (callback == nullptr) {
        LOG_WARNING(Lib_UserService, "called with NULL callback");
        return ORBIS_USER_SERVICE_ERROR_INVALID_ARGUMENT;
    }

    std::scoped_lock lock{g_user_service_callbacks_mutex};
    auto it = std::remove_if(g_user_service_callbacks.begin(), g_user_service_callbacks.end(),
                             [callback, userdata](const UserServiceEventCallbackEntry& entry) {
                                 return entry.func == callback &&
                                        (userdata == nullptr || entry.userdata == userdata);
                             });
    g_user_service_callbacks.erase(it, g_user_service_callbacks.end());
    LOG_INFO(Lib_UserService, "called callback={:p}, userdata={}",
             reinterpret_cast<const void*>(callback), userdata);
    return ORBIS_OK;
}

int PS4_SYSV_ABI Func_8AC6DC4168D5FEA5() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI Func_A6BDC9DFDAFD02B4() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI Func_BB9491DFE6B4953C() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI Func_D2B814603E7B4477() {
    LOG_ERROR(Lib_UserService, "(STUBBED) called");
    return ORBIS_OK;
}

void RegisterLib(HleModuleDefinition& module) {
    g_shadnet_enabled = EmulatorSettings.IsShadNetEnabled();
    auto& lib_forshellcore =
        module.AddLibrary("libSceUserServiceForShellCore", 1, "libSceUserService");
    lib_forshellcore.Export<&sceUserServiceInitializeForShellCore>("Psl9mfs3duM");
    lib_forshellcore.Export<&sceUserServiceTerminateForShellCore>("CydP+QtA0KI");

    auto& lib = module.AddLibrary("libSceUserService", 1, "libSceUserService");
    lib.Export<&sceUserServiceDestroyUser>("GC18r56Bp7Y");
    lib.Export<&sceUserServiceGetAccessibilityKeyremapData>("g6ojqW3c8Z4");
    lib.Export<&sceUserServiceGetAccessibilityKeyremapEnable>("xrtki9sUopg");
    lib.Export<&sceUserServiceGetAccessibilityPressAndHoldDelay>("ZKJtxdgvzwg");
    lib.Export<&sceUserServiceGetAccessibilityVibration>("qWYHOFwqCxY");
    lib.Export<&sceUserServiceGetAccessibilityZoom>("1zDEFUmBdoo");
    lib.Export<&sceUserServiceGetAccessibilityZoomEnabled>("hD-H81EN9Vg");
    lib.Export<&sceUserServiceGetAccountRemarks>("7zu3F7ykVeo");
    lib.Export<&sceUserServiceGetAgeVerified>("oJzfZxZchX4");
    lib.Export<&sceUserServiceGetAppearOfflineSetting>("6r4hDyrRUGg");
    lib.Export<&sceUserServiceGetAppSortOrder>("PhXZbj4wVhE");
    lib.Export<&sceUserServiceGetAutoLoginEnabled>("nqDEnj7M0QE");
    lib.Export<&sceUserServiceGetCreatedVersion>("WGXOvoUwrOs");
    lib.Export<&sceUserServiceGetCurrentUserGroupIndex>("5G-MA1x5utw");
    lib.Export<&sceUserServiceGetDefaultNewUserGroupName>("1U5cFdTdso0");
    lib.Export<&sceUserServiceGetDeletedUserInfo>("NiTGNLkBc-Q");
    lib.Export<&sceUserServiceGetDiscPlayerFlag>("RdpmnHZ3Q9M");
    lib.Export<&sceUserServiceGetEvent>("yH17Q6NWtVg");
    lib.Export<&sceUserServiceGetEventCalendarType>("zs60MvClEkc");
    lib.Export<&sceUserServiceGetEventFilterTeamEvent>("TwELPoqW8tA");
    lib.Export<&sceUserServiceGetEventSortEvent>("ygVuZ1Hb-nc");
    lib.Export<&sceUserServiceGetEventSortTitle>("aaC3005VtY4");
    lib.Export<&sceUserServiceGetEventUiFlag>("kUaJUV1b+PM");
    lib.Export<&sceUserServiceGetEventVsh>("3wTtZ3c2+0A");
    lib.Export<&sceUserServiceGetFaceRecognitionDeleteCount>("uRU0lQe+9xY");
    lib.Export<&sceUserServiceGetFaceRecognitionRegisterCount>("fbCC0yo2pVQ");
    lib.Export<&sceUserServiceGetFileBrowserFilter>("k-7kxXGr+r0");
    lib.Export<&sceUserServiceGetFileBrowserSortContent>("fCBpPJbELDk");
    lib.Export<&sceUserServiceGetFileBrowserSortTitle>("UYR9fcPXDUE");
    lib.Export<&sceUserServiceGetFileSelectorFilter>("FsOBy3JfbrM");
    lib.Export<&sceUserServiceGetFileSelectorSortContent>("IAB7wscPwio");
    lib.Export<&sceUserServiceGetFileSelectorSortTitle>("6Et3d4p1u8c");
    lib.Export<&sceUserServiceGetForegroundUser>("eNb53LQJmIM");
    lib.Export<&sceUserServiceGetFriendCustomListLastFocus>("eMGF77hKF6U");
    lib.Export<&sceUserServiceGetFriendFlag>("wBGmrRTUC14");
    lib.Export<&sceUserServiceGetGlsAccessTokenNiconicoLive>("64PEUYPuK98");
    lib.Export<&sceUserServiceGetGlsAccessTokenTwitch>("8Y+aDvVGLiw");
    lib.Export<&sceUserServiceGetGlsAccessTokenUstream>("V7ZG7V+dd08");
    lib.Export<&sceUserServiceGetGlsAnonymousUserId>("QqZ1A3vukFM");
    lib.Export<&sceUserServiceGetGlsBcTags>("FP4TKrdRXXM");
    lib.Export<&sceUserServiceGetGlsBcTitle>("yX-TpbFAYxo");
    lib.Export<&sceUserServiceGetGlsBroadcastChannel>("Mm4+PSflHbM");
    lib.Export<&sceUserServiceGetGlsBroadcastersComment>("NpEYVDOyjRk");
    lib.Export<&sceUserServiceGetGlsBroadcastersCommentColor>("WvM21J1SI0U");
    lib.Export<&sceUserServiceGetGlsBroadcastService>("HxNRiCWfVFw");
    lib.Export<&sceUserServiceGetGlsBroadcastUiLayout>("6ZQ4kfhM37c");
    lib.Export<&sceUserServiceGetGlsCamCrop>("YmmFiEoegko");
    lib.Export<&sceUserServiceGetGlsCameraBgFilter>("Y5U66nk0bUc");
    lib.Export<&sceUserServiceGetGlsCameraBrightness>("LbQ-jU9jOsk");
    lib.Export<&sceUserServiceGetGlsCameraChromaKeyLevel>("91kOKRnkrhE");
    lib.Export<&sceUserServiceGetGlsCameraContrast>("1ppzHkQhiNs");
    lib.Export<&sceUserServiceGetGlsCameraDepthLevel>("jIe8ZED06XI");
    lib.Export<&sceUserServiceGetGlsCameraEdgeLevel>("0H51EFxR3mc");
    lib.Export<&sceUserServiceGetGlsCameraEffect>("rLEw4n5yI40");
    lib.Export<&sceUserServiceGetGlsCameraEliminationLevel>("+Prbx5iagl0");
    lib.Export<&sceUserServiceGetGlsCameraPosition>("F0wuEvioQd4");
    lib.Export<&sceUserServiceGetGlsCameraReflection>("GkcHilidQHk");
    lib.Export<&sceUserServiceGetGlsCameraSize>("zBLxX8JRMoo");
    lib.Export<&sceUserServiceGetGlsCameraTransparency>("O1nURsxyYmk");
    lib.Export<&sceUserServiceGetGlsCommunityId>("4TOEFdmFVcI");
    lib.Export<&sceUserServiceGetGlsFloatingMessage>("+29DSndZ9Oc");
    lib.Export<&sceUserServiceGetGlsHintFlag>("ki81gh1yZDM");
    lib.Export<&sceUserServiceGetGlsInitSpectating>("zR+J2PPJgSU");
    lib.Export<&sceUserServiceGetGlsIsCameraHidden>("8IqdtMmc5Uc");

    lib.Export<&sceUserServiceGetGlsIsFacebookEnabled>("f5lAVp0sFNo");
    lib.Export<&sceUserServiceGetGlsIsMuteEnabled>("W3neFYAvZss");
    lib.Export<&sceUserServiceGetGlsIsRecDisabled>("4IXuUaBxzEg");
    lib.Export<&sceUserServiceGetGlsIsRecievedMessageHidden>("hyW5w855fk4");
    lib.Export<&sceUserServiceGetGlsIsTwitterEnabled>("Xp9Px0V0tas");
    lib.Export<&sceUserServiceGetGlsLanguageFilter>("uMkqgm70thg");
    lib.Export<&sceUserServiceGetGlsLfpsSortOrder>("LyXzCtzleAQ");
    lib.Export<&sceUserServiceGetGlsLiveQuality>("CvwCMJtzp1I");
    lib.Export<&sceUserServiceGetGlsLiveQuality2>("Z+dzNaClq7w");
    lib.Export<&sceUserServiceGetGlsLiveQuality3>("X5On-7hVCs0");
    lib.Export<&sceUserServiceGetGlsLiveQuality4>("+qAE4tRMrXk");
    lib.Export<&sceUserServiceGetGlsLiveQuality5>("4ys00CRU6V8");
    lib.Export<&sceUserServiceGetGlsMessageFilterLevel>("75cwn1y2ffk");
    lib.Export<&sceUserServiceGetGlsTtsFlags>("+NVJMeISrM4");
    lib.Export<&sceUserServiceGetGlsTtsPitch>("eQrBbMmZ1Ss");
    lib.Export<&sceUserServiceGetGlsTtsSpeed>("BCDA6jn4HVY");
    lib.Export<&sceUserServiceGetGlsTtsVolume>("SBurFYk7M74");
    lib.Export<&sceUserServiceGetHmuBrightness>("YVzw4T1fnS4");
    lib.Export<&sceUserServiceGetHmuZoom>("O8ONJV3b8jg");
    lib.Export<&sceUserServiceGetHoldAudioOutDevice>("VjLkKY0CQew");
    lib.Export<&sceUserServiceGetHomeDirectory>("J-KEr4gUEvQ");
    lib.Export<&sceUserServiceGetImeAutoCapitalEnabled>("yLNm3n7fgpw");
    lib.Export<&sceUserServiceGetImeInitFlag>("gnViUj0ab8U");
    lib.Export<&sceUserServiceGetImeInputType>("zru8Zhuy1UY");
    lib.Export<&sceUserServiceGetImeLastUnit>("2-b8QbU+HNc");
    lib.Export<&sceUserServiceGetImePointerMode>("NNblpSGxrY8");
    lib.Export<&sceUserServiceGetImePredictiveTextEnabled>("YUhBM-ASEcA");
    lib.Export<&sceUserServiceGetImeRunCount>("IWEla-izyTs");
    lib.Export<&sceUserServiceGetInitialUser>("CdWp0oHWGr0");
    lib.Export<&sceUserServiceGetIPDLeft>("PQlF4cjUz9U");
    lib.Export<&sceUserServiceGetIPDRight>("UDx67PTzB20");
    lib.Export<&sceUserServiceGetIsFakePlus>("IKk3EGj+xRI");
    lib.Export<&sceUserServiceGetIsQuickSignup>("MzVmbq2IVCo");
    lib.Export<&sceUserServiceGetIsRemotePlayAllowed>("Lgi5A4fQwHc");
    lib.Export<&sceUserServiceGetJapaneseInputType>("u-dCVE6fQAU");
    lib.Export<&sceUserServiceGetKeyboardType>("Ta52bXx5Tek");
    lib.Export<&sceUserServiceGetKeyRepeatSpeed>("XUT7ad-BUMc");
    lib.Export<&sceUserServiceGetKeyRepeatStartingTime>("iWpzXixD0UE");
    lib.Export<&sceUserServiceGetKratosPrimaryUser>("uAPBw-7641s");
    lib.Export<&sceUserServiceGetLastLoginOrder>("4nUbGGBcGco");
    lib.Export<&sceUserServiceGetLightBarBaseBrightness>("q+7UTGELzj4");
    lib.Export<&sceUserServiceGetLoginFlag>("QNk7qD4dlD4");
    lib.Export<&sceUserServiceGetLoginUserIdList>("fPhymKNvK-A");
    lib.Export<&sceUserServiceGetMicLevel>("YfDgKz5SolU");
    lib.Export<&sceUserServiceGetMouseHandType>("sukPd-xBDjM");
    lib.Export<&sceUserServiceGetMousePointerSpeed>("Y5zgw69ndoE");
    lib.Export<&sceUserServiceGetNotificationBehavior>("3oqgIFPVkV8");
    lib.Export<&sceUserServiceGetNotificationSettings>("5iqtUryI-hI");
    lib.Export<&sceUserServiceGetNpAccountId>("6dfDreosXGY");
    lib.Export<&sceUserServiceGetNpAccountUpgradeFlag>("Veo1PbQZzG4");
    lib.Export<&sceUserServiceGetNpAge>("OySMIASmH0Y");
    lib.Export<&sceUserServiceGetNpAuthErrorFlag>("nlOWAiRyxkA");
    lib.Export<&sceUserServiceGetNpCountryCode>("8vhI2SwEfes");
    lib.Export<&sceUserServiceGetNpDateOfBirth>("YyC7QCLoSxY");
    lib.Export<&sceUserServiceGetNpEnv>("-YcNkLzNGmY");
    lib.Export<&sceUserServiceGetNpLanguageCode>("J4ten1IOe5w");
    lib.Export<&sceUserServiceGetNpLanguageCode2>("ruF+U6DexT4");
    lib.Export<&sceUserServiceGetNpLoginId>("W5RgPUuv35Y");
    lib.Export<&sceUserServiceGetNpMAccountId>("j-CnRJn3K+Q");
    lib.Export<&sceUserServiceGetNpNpId>("5Ds-y6A1nAI");
    lib.Export<&sceUserServiceGetNpOfflineAccountAdult>("auc64RJAcus");
    lib.Export<&sceUserServiceGetNpOfflineAccountId>("fEy0EW0AR18");
    lib.Export<&sceUserServiceGetNpOnlineId>("if-BeWwY0aU");
    lib.Export<&sceUserServiceGetNpSubAccount>("wCGnkXhpRL4");

    lib.Export<&sceUserServiceGetPadSpeakerVolume>("zNvCnHpkPmM");
    lib.Export<&sceUserServiceGetParentalBdAge>("lXKtAHMrwig");
    lib.Export<&sceUserServiceGetParentalBrowser>("t04S4aC0LCM");
    lib.Export<&sceUserServiceGetParentalDvd>("5vtFYXFJ7OU");
    lib.Export<&sceUserServiceGetParentalDvdRegion>("d9DOmIk9-y4");
    lib.Export<&sceUserServiceGetParentalGame>("OdiXSuoIK7c");
    lib.Export<&sceUserServiceGetParentalGameAgeLevel>("oXARzvLAiyc");
    lib.Export<&sceUserServiceGetParentalMorpheus>("yXvfR+AcgaY");
    lib.Export<&sceUserServiceGetPartyMuteList>("UeIv6aNXlOw");
    lib.Export<&sceUserServiceGetPartyMuteListA>("aq1jwlgyOV4");
    lib.Export<&sceUserServiceGetPartySettingFlags>("yARnQeWzhdM");
    lib.Export<&sceUserServiceGetPasscode>("X5rJZNDZ2Ss");
    lib.Export<&sceUserServiceGetPbtcAdditionalTime>("m1h-E6BU6CA");
    lib.Export<&sceUserServiceGetPbtcFlag>("HsOlaoGngDc");
    lib.Export<&sceUserServiceGetPbtcFridayDuration>("3DuTkVXaj9Y");
    lib.Export<&sceUserServiceGetPbtcFridayHoursEnd>("5dM-i0Ox2d8");
    lib.Export<&sceUserServiceGetPbtcFridayHoursStart>("vcd5Kfs1QeA");
    lib.Export<&sceUserServiceGetPbtcMode>("Q5Um9Yri-VA");
    lib.Export<&sceUserServiceGetPbtcMondayDuration>("NnvYm9PFJiw");
    lib.Export<&sceUserServiceGetPbtcMondayHoursEnd>("42K0F17ml9c");
    lib.Export<&sceUserServiceGetPbtcMondayHoursStart>("WunW7G5bHYo");
    lib.Export<&sceUserServiceGetPbtcPlayTime>("JrFGcFUL0lg");
    lib.Export<&sceUserServiceGetPbtcPlayTimeLastUpdated>("R6ldE-2ON1w");
    lib.Export<&sceUserServiceGetPbtcSaturdayDuration>("DembpCGx9DU");
    lib.Export<&sceUserServiceGetPbtcSaturdayHoursEnd>("Cf8NftzheE4");
    lib.Export<&sceUserServiceGetPbtcSaturdayHoursStart>("+1qj-S-k6m0");
    lib.Export<&sceUserServiceGetPbtcSundayDuration>("JVMIyR8vDec");
    lib.Export<&sceUserServiceGetPbtcSundayHoursEnd>("J+bKHRzY4nw");
    lib.Export<&sceUserServiceGetPbtcSundayHoursStart>("J+cECJ7CBFM");
    lib.Export<&sceUserServiceGetPbtcThursdayDuration>("z-hJNdfLRN0");
    lib.Export<&sceUserServiceGetPbtcThursdayHoursEnd>("BkOBCo0sdLM");
    lib.Export<&sceUserServiceGetPbtcThursdayHoursStart>("T70Qyzo51uw");
    lib.Export<&sceUserServiceGetPbtcTuesdayDuration>("UPDgXiV1Zp0");
    lib.Export<&sceUserServiceGetPbtcTuesdayHoursEnd>("Kpds+6CpTus");
    lib.Export<&sceUserServiceGetPbtcTuesdayHoursStart>("azCh0Ibz8ls");
    lib.Export<&sceUserServiceGetPbtcTzOffset>("NjEMsEjXlTY");
    lib.Export<&sceUserServiceGetPbtcWednesdayDuration>("VwF4r--aouQ");
    lib.Export<&sceUserServiceGetPbtcWednesdayHoursEnd>("nxGZSi5FEwc");
    lib.Export<&sceUserServiceGetPbtcWednesdayHoursStart>("7Wes8MVwuoM");
    lib.Export<&sceUserServiceGetPlayTogetherFlags>("yAWUqugjPvE");
    lib.Export<&sceUserServiceGetPsnPasswordForDebug>("VSQR9qYpaCM");
    lib.Export<&sceUserServiceGetRegisteredHomeUserIdList>("OVdVBcejvmQ");
    lib.Export<&sceUserServiceGetRegisteredUserIdList>("5EiQCnL2G1Y");
    lib.Export<&sceUserServiceGetSaveDataAutoUpload>("UxrSdH6jA3E");
    lib.Export<&sceUserServiceGetSaveDataSort>("pVsEKLk5bIA");
    lib.Export<&sceUserServiceGetSaveDataTutorialFlag>("88+nqBN-SQM");
    lib.Export<&sceUserServiceGetSecureHomeDirectory>("xzQVBcKYoI8");
    lib.Export<&sceUserServiceGetShareButtonAssign>("zsJcWtE81Rk");
    lib.Export<&sceUserServiceGetShareDailymotionAccessToken>("NjhK36GfEGQ");
    lib.Export<&sceUserServiceGetShareDailymotionRefreshToken>("t-I2Lbj8a+0");
    lib.Export<&sceUserServiceGetSharePlayFlags>("lrPF-kNBPro");
    lib.Export<&sceUserServiceGetSharePlayFramerateHost>("eC88db1i-f8");
    lib.Export<&sceUserServiceGetSharePlayResolutionHost>("ttiSviAPLXI");
    lib.Export<&sceUserServiceGetShareStatus>("YnXM2saZkl4");
    lib.Export<&sceUserServiceGetShareStatus2>("wMtSHLNAVj0");
    lib.Export<&sceUserServiceGetSystemLoggerHashedAccountId>("8no2rlDjl7o");
    lib.Export<&sceUserServiceGetSystemLoggerHashedAccountIdClockType>("vW2qWKYmlvw");
    lib.Export<&sceUserServiceGetSystemLoggerHashedAccountIdParam>("Zr4h+Bbx0do");
    lib.Export<&sceUserServiceGetSystemLoggerHashedAccountIdTtl>("cf9BIMy4muY");
    lib.Export<&sceUserServiceGetTeamShowAboutTeam>("AGDKupLjTZM");
    lib.Export<&sceUserServiceGetThemeBgImageDimmer>("EZJecX+WvJc");
    lib.Export<&sceUserServiceGetThemeBgImageWaveColor>("POVfvCDcVUw");
    lib.Export<&sceUserServiceGetThemeBgImageZoom>("qI2HG1pV+OA");
    lib.Export<&sceUserServiceGetThemeEntitlementId>("x6m8P9DBPSc");

    lib.Export<&sceUserServiceGetThemeHomeShareOwner>("K8Nh6fhmYkc");
    lib.Export<&sceUserServiceGetThemeTextShadow>("EgEPXDie5XQ");
    lib.Export<&sceUserServiceGetThemeWaveColor>("WaHZGp0Vn2k");
    lib.Export<&sceUserServiceGetTopMenuLimitItem>("IxCpDYsiTX0");
    lib.Export<&sceUserServiceGetTopMenuNotificationFlag>("SykFcJEGvz4");
    lib.Export<&sceUserServiceGetTopMenuTutorialFlag>("MG+ObGDYePw");
    lib.Export<&sceUserServiceGetTraditionalChineseInputType>("oXVAQutr3Ns");
    lib.Export<&sceUserServiceGetUserColor>("lUoqwTQu4Go");
    lib.Export<&sceUserServiceGetUserGroupName>("1+nxJ4awLH8");
    lib.Export<&sceUserServiceGetUserGroupNameList>("ga2z3AAn8XI");
    lib.Export<&sceUserServiceGetUserGroupNum>("xzdhJrL3Hns");
    lib.Export<&sceUserServiceGetUserName>("1xxcMiGu2fo");
    lib.Export<&sceUserServiceGetUserStatus>("RJX7T4sjNgI");
    lib.Export<&sceUserServiceGetVibrationEnabled>("O0mtfoE5Cek");
    lib.Export<&sceUserServiceGetVoiceRecognitionLastUsedOsk>("T4L2vVa0zuA");
    lib.Export<&sceUserServiceGetVoiceRecognitionTutorialState>("-jRGLt2Dbe4");
    lib.Export<&sceUserServiceGetVolumeForController>("ld396XJQPgM");
    lib.Export<&sceUserServiceGetVolumeForGenericUSB>("TEsQ0HWJ8R4");
    lib.Export<&sceUserServiceGetVolumeForMorpheusSidetone>("r2QuHIT8u9I");
    lib.Export<&sceUserServiceGetVolumeForSidetone>("3UZADLBXpiA");
    lib.Export<&sceUserServiceInitialize>("j3YMu1MVNNo");
    lib.Export<&sceUserServiceInitialize2>("az-0R6eviZ0");
    lib.Export<&sceUserServiceIsGuestUser>("FnWkLNOmJXw");
    lib.Export<&sceUserServiceIsKratosPrimaryUser>("mNnB2PWMSgw");
    lib.Export<&sceUserServiceIsKratosUser>("pZL154KvMjU");
    lib.Export<&sceUserServiceIsLoggedIn>("MZxH8029+Wg");
    lib.Export<&sceUserServiceIsLoggedInWithoutLock>("hTdcWcUUcrk");
    lib.Export<&sceUserServiceIsSharePlayClientUser>("-7XgCmEwKrs");
    lib.Export<&sceUserServiceIsUserStorageAccountBound>("TLrDgrPYTDo");
    lib.Export<&sceUserServiceLogin>("uvVR70ZxFrQ");
    lib.Export<&sceUserServiceLogout>("3T9y5xDcfOk");
    lib.Export<&sceUserServiceRegisterEventCallback>("wuI7c7UNk0A");
    lib.Export<&sceUserServiceSetAccessibilityKeyremapData>("SfGVfyEN8iw");
    lib.Export<&sceUserServiceSetAccessibilityKeyremapEnable>("ZP0ti1CRxNA");
    lib.Export<&sceUserServiceSetAccessibilityZoom>("HKu68cVzctg");
    lib.Export<&sceUserServiceSetAccountRemarks>("vC-uSETCFUY");
    lib.Export<&sceUserServiceSetAgeVerified>("gBLMGhB6B9E");
    lib.Export<&sceUserServiceSetAppearOfflineSetting>("7IiUdURpH0k");
    lib.Export<&sceUserServiceSetAppSortOrder>("b5-tnLcyUQE");
    lib.Export<&sceUserServiceSetAutoLoginEnabled>("u-E+6d9PiP8");
    lib.Export<&sceUserServiceSetCreatedVersion>("feqktbQD1eo");
    lib.Export<&sceUserServiceSetDiscPlayerFlag>("m8VtSd5I5og");
    lib.Export<&sceUserServiceSetEventCalendarType>("wV3jlvsT5jA");
    lib.Export<&sceUserServiceSetEventFilterTeamEvent>("rez819wV7AU");
    lib.Export<&sceUserServiceSetEventSortEvent>("uhwssTtt3yo");
    lib.Export<&sceUserServiceSetEventSortTitle>("XEgdhGfqRpI");
    lib.Export<&sceUserServiceSetEventUiFlag>("Ty9wanVDC9k");
    lib.Export<&sceUserServiceSetFaceRecognitionDeleteCount>("snOzH0NQyO0");
    lib.Export<&sceUserServiceSetFaceRecognitionRegisterCount>("jiMNYgxzT-4");
    lib.Export<&sceUserServiceSetFileBrowserFilter>("M9noOXMhlGo");
    lib.Export<&sceUserServiceSetFileBrowserSortContent>("Xy4rq8gpYHU");
    lib.Export<&sceUserServiceSetFileBrowserSortTitle>("wN5zRLw4J6A");
    lib.Export<&sceUserServiceSetFileSelectorFilter>("hP2q9Eb5hf0");
    lib.Export<&sceUserServiceSetFileSelectorSortContent>("Fl52JeSLPyw");
    lib.Export<&sceUserServiceSetFileSelectorSortTitle>("Llv693Nx+nU");
    lib.Export<&sceUserServiceSetForegroundUser>("MgBIXUkGtpE");
    lib.Export<&sceUserServiceSetFriendCustomListLastFocus>("fK4AIM0knFQ");
    lib.Export<&sceUserServiceSetFriendFlag>("5cK+UC54Oz4");
    lib.Export<&sceUserServiceSetGlsAccessTokenNiconicoLive>("VEUKQumI5B8");
    lib.Export<&sceUserServiceSetGlsAccessTokenTwitch>("0D2xtHQYxII");
    lib.Export<&sceUserServiceSetGlsAccessTokenUstream>("vdBd3PMBFp4");
    lib.Export<&sceUserServiceSetGlsAnonymousUserId>("TerdSx+FXrc");
    lib.Export<&sceUserServiceSetGlsBcTags>("UdZhN1nVYfw");
    lib.Export<&sceUserServiceSetGlsBcTitle>("hJ5gj+Pv3-M");

    lib.Export<&sceUserServiceSetGlsBroadcastChannel>("OALd6SmF220");
    lib.Export<&sceUserServiceSetGlsBroadcastersComment>("ZopdvNlYFHc");
    lib.Export<&sceUserServiceSetGlsBroadcastersCommentColor>("f5DDIXCTxww");
    lib.Export<&sceUserServiceSetGlsBroadcastService>("LIBEeNNfeQo");
    lib.Export<&sceUserServiceSetGlsBroadcastUiLayout>("RdAvEmks-ZE");
    lib.Export<&sceUserServiceSetGlsCamCrop>("HYMgE5B62QY");
    lib.Export<&sceUserServiceSetGlsCameraBgFilter>("N-xzO5-livc");
    lib.Export<&sceUserServiceSetGlsCameraBrightness>("GxqMYA60BII");
    lib.Export<&sceUserServiceSetGlsCameraChromaKeyLevel>("Di05lHWmCLU");
    lib.Export<&sceUserServiceSetGlsCameraContrast>("gGbu3TZiXeU");
    lib.Export<&sceUserServiceSetGlsCameraDepthLevel>("8PXQIdRsZIE");
    lib.Export<&sceUserServiceSetGlsCameraEdgeLevel>("56bliV+tc0Y");
    lib.Export<&sceUserServiceSetGlsCameraEffect>("ghjrbwjC0VE");
    lib.Export<&sceUserServiceSetGlsCameraEliminationLevel>("YnBnZpr3UJg");
    lib.Export<&sceUserServiceSetGlsCameraPosition>("wWZzH-BwWuA");
    lib.Export<&sceUserServiceSetGlsCameraReflection>("pnHR-aj9edo");
    lib.Export<&sceUserServiceSetGlsCameraSize>("rriXMS0a7BM");
    lib.Export<&sceUserServiceSetGlsCameraTransparency>("0e0wzFADy0I");
    lib.Export<&sceUserServiceSetGlsCommunityId>("wQDizdO49CA");
    lib.Export<&sceUserServiceSetGlsFloatingMessage>("t1oU0+93b+s");
    lib.Export<&sceUserServiceSetGlsHintFlag>("bdJdX2bKo2E");
    lib.Export<&sceUserServiceSetGlsInitSpectating>("vRgpAhKJJ+M");
    lib.Export<&sceUserServiceSetGlsIsCameraHidden>("EjxE+-VvuJ4");
    lib.Export<&sceUserServiceSetGlsIsFacebookEnabled>("HfQTiMSCHJk");
    lib.Export<&sceUserServiceSetGlsIsMuteEnabled>("63t6w0MgG8I");
    lib.Export<&sceUserServiceSetGlsIsRecDisabled>("6oZ3DZGzjIE");
    lib.Export<&sceUserServiceSetGlsIsRecievedMessageHidden>("AmJ3FJxT7r8");
    lib.Export<&sceUserServiceSetGlsIsTwitterEnabled>("lsdxBeRnEes");
    lib.Export<&sceUserServiceSetGlsLanguageFilter>("wgVAwa31l0E");
    lib.Export<&sceUserServiceSetGlsLfpsSortOrder>("rDkflpHzrRE");
    lib.Export<&sceUserServiceSetGlsLiveQuality>("qT8-eJKe+rI");
    lib.Export<&sceUserServiceSetGlsLiveQuality2>("hQ72M-YRb8g");
    lib.Export<&sceUserServiceSetGlsLiveQuality3>("ZWAUCzgSQ2Q");
    lib.Export<&sceUserServiceSetGlsLiveQuality4>("HwFpasG4+kM");
    lib.Export<&sceUserServiceSetGlsLiveQuality5>("Ov8hs+c1GNY");
    lib.Export<&sceUserServiceSetGlsMessageFilterLevel>("fm7XpsO++lk");
    lib.Export<&sceUserServiceSetGlsTtsFlags>("Lge4s3h8BFA");
    lib.Export<&sceUserServiceSetGlsTtsPitch>("NB9-D-o3hN0");
    lib.Export<&sceUserServiceSetGlsTtsSpeed>("2EWfAroUQE4");
    lib.Export<&sceUserServiceSetGlsTtsVolume>("QzeIQXyavtU");
    lib.Export<&sceUserServiceSetHmuBrightness>("WU5s+cPzO8Y");
    lib.Export<&sceUserServiceSetHmuZoom>("gQh8NaCbRqo");
    lib.Export<&sceUserServiceSetHoldAudioOutDevice>("7pif5RySi+s");
    lib.Export<&sceUserServiceSetImeAutoCapitalEnabled>("8TGeI5PAabg");
    lib.Export<&sceUserServiceSetImeInitFlag>("3fcBoTACkWY");
    lib.Export<&sceUserServiceSetImeInputType>("Ghu0khDguq8");
    lib.Export<&sceUserServiceSetImeLastUnit>("hjlUn9UCgXg");
    lib.Export<&sceUserServiceSetImePointerMode>("19uCF96mfos");
    lib.Export<&sceUserServiceSetImePredictiveTextEnabled>("NiwMhCbg764");
    lib.Export<&sceUserServiceSetImeRunCount>("AZFXXpZJEPI");
    lib.Export<&sceUserServiceSetIPDLeft>("Izy+4XmTBB8");
    lib.Export<&sceUserServiceSetIPDRight>("z-lbCrpteB4");
    lib.Export<&sceUserServiceSetIsFakePlus>("7SE4sjhlOCI");
    lib.Export<&sceUserServiceSetIsQuickSignup>("nNn8Gnn+E6Y");
    lib.Export<&sceUserServiceSetIsRemotePlayAllowed>("AQ680L4Sr74");
    lib.Export<&sceUserServiceSetJapaneseInputType>("lAR1nkEoMBo");
    lib.Export<&sceUserServiceSetKeyboardType>("dCdhOJIOtR4");
    lib.Export<&sceUserServiceSetKeyRepeatSpeed>("zs4i9SEHy0g");
    lib.Export<&sceUserServiceSetKeyRepeatStartingTime>("FfXgMSmZLfk");
    lib.Export<&sceUserServiceSetLightBarBaseBrightness>("dlBQfiDOklQ");
    lib.Export<&sceUserServiceSetLoginFlag>("Zdd5gybtsi0");
    lib.Export<&sceUserServiceSetMicLevel>("c9U2pk4Ao9w");
    lib.Export<&sceUserServiceSetMouseHandType>("lg2I8bETiZo");
    lib.Export<&sceUserServiceSetMousePointerSpeed>("omf6BE2-FPo");

    lib.Export<&sceUserServiceSetNotificationBehavior>("uisYUWMn-+U");
    lib.Export<&sceUserServiceSetNotificationSettings>("X9Jgur0QtLE");
    lib.Export<&sceUserServiceSetNpAccountUpgradeFlag>("SkE5SnCFjQk");
    lib.Export<&sceUserServiceSetNpAge>("nGacpiUONQ0");
    lib.Export<&sceUserServiceSetNpAuthErrorFlag>("om4jx+pJlQo");
    lib.Export<&sceUserServiceSetNpCountryCode>("Z5t2LiajkAQ");
    lib.Export<&sceUserServiceSetNpDateOfBirth>("cGvpAO63abg");
    lib.Export<&sceUserServiceSetNpEnv>("JifncjTlXV8");
    lib.Export<&sceUserServiceSetNpLanguageCode>("D7lbcn6Uxho");
    lib.Export<&sceUserServiceSetNpLanguageCode2>("oHRrt1cfbBI");
    lib.Export<&sceUserServiceSetNpLoginId>("Zgq19lM+u2U");
    lib.Export<&sceUserServiceSetNpMAccountId>("8W+8vFlIPuA");
    lib.Export<&sceUserServiceSetNpNpId>("0Xsfib8bq3M");
    lib.Export<&sceUserServiceSetNpOfflineAccountAdult>("j6FgkXhxp1Y");
    lib.Export<&sceUserServiceSetNpOnlineId>("pubVXAG+Juc");
    lib.Export<&sceUserServiceSetNpSubAccount>("ng4XlNFMiCo");
    lib.Export<&sceUserServiceSetPadSpeakerVolume>("41kc2YhzZoU");
    lib.Export<&sceUserServiceSetParentalBdAge>("KJw6rahYNdQ");
    lib.Export<&sceUserServiceSetParentalBrowser>("6jPYBCGQgiQ");
    lib.Export<&sceUserServiceSetParentalDvd>("UT8+lb5fypc");
    lib.Export<&sceUserServiceSetParentalDvdRegion>("NJpUvo+rezg");
    lib.Export<&sceUserServiceSetParentalGame>("gRI+BnPA6UI");
    lib.Export<&sceUserServiceSetParentalGameAgeLevel>("BPFs-TiU+8Q");
    lib.Export<&sceUserServiceSetParentalMorpheus>("mmFgyjXMQBs");
    lib.Export<&sceUserServiceSetPartyMuteList>("ZsyQjvVFHnk");
    lib.Export<&sceUserServiceSetPartyMuteListA>("97ZkWubtMk0");
    lib.Export<&sceUserServiceSetPartySettingFlags>("IiwhRynrDnQ");
    lib.Export<&sceUserServiceSetPasscode>("7LCq4lSlmw4");
    lib.Export<&sceUserServiceSetPbtcAdditionalTime>("dukLb11bY9c");
    lib.Export<&sceUserServiceSetPbtcFlag>("JK0fCuBEWJM");
    lib.Export<&sceUserServiceSetPbtcFridayDuration>("RUrfnne6Dds");
    lib.Export<&sceUserServiceSetPbtcFridayHoursEnd>("YWmKJ8pWEkw");
    lib.Export<&sceUserServiceSetPbtcFridayHoursStart>("GMLAWOO7I2Y");
    lib.Export<&sceUserServiceSetPbtcMode>("94ZcZmcnXK4");
    lib.Export<&sceUserServiceSetPbtcMondayDuration>("SoxZWGb3l0U");
    lib.Export<&sceUserServiceSetPbtcMondayHoursEnd>("uBDKFasVr2c");
    lib.Export<&sceUserServiceSetPbtcMondayHoursStart>("7XIlJQQZ2fg");
    lib.Export<&sceUserServiceSetPbtcPlayTime>("ABoN0o46u8E");
    lib.Export<&sceUserServiceSetPbtcPlayTimeLastUpdated>("VXdkxm-AaIg");
    lib.Export<&sceUserServiceSetPbtcSaturdayDuration>("RTrsbjUnFNo");
    lib.Export<&sceUserServiceSetPbtcSaturdayHoursEnd>("8wVUn7AO8mA");
    lib.Export<&sceUserServiceSetPbtcSaturdayHoursStart>("p2NKAA3BS6k");
    lib.Export<&sceUserServiceSetPbtcSundayDuration>("hGnwgvLREHM");
    lib.Export<&sceUserServiceSetPbtcSundayHoursEnd>("rp4DB+ICfcg");
    lib.Export<&sceUserServiceSetPbtcSundayHoursStart>("cTpHiHGMWpk");
    lib.Export<&sceUserServiceSetPbtcThursdayDuration>("R9vnyf-B1pU");
    lib.Export<&sceUserServiceSetPbtcThursdayHoursEnd>("W3oNrewI7bc");
    lib.Export<&sceUserServiceSetPbtcThursdayHoursStart>("JO5QXiyBcjQ");
    lib.Export<&sceUserServiceSetPbtcTuesdayDuration>("YX-64Vjk5oM");
    lib.Export<&sceUserServiceSetPbtcTuesdayHoursEnd>("MtE3Me0UJKc");
    lib.Export<&sceUserServiceSetPbtcTuesdayHoursStart>("bLfjqFmN4s4");
    lib.Export<&sceUserServiceSetPbtcTzOffset>("HsjvaxD7veE");
    lib.Export<&sceUserServiceSetPbtcWednesdayDuration>("EqfGtRCryNg");
    lib.Export<&sceUserServiceSetPbtcWednesdayHoursEnd>("uZG5rmROeg4");
    lib.Export<&sceUserServiceSetPbtcWednesdayHoursStart>("dDaO7svUM8w");
    lib.Export<&sceUserServiceSetPlayTogetherFlags>("pmW5v9hORos");
    lib.Export<&sceUserServiceSetPsnPasswordForDebug>("nCfhbtuZbk8");
    lib.Export<&sceUserServiceSetSaveDataAutoUpload>("ksUJCL0Hq20");
    lib.Export<&sceUserServiceSetSaveDataSort>("pfz4rzKJc6g");
    lib.Export<&sceUserServiceSetSaveDataTutorialFlag>("zq45SROKj9Q");
    lib.Export<&sceUserServiceSetShareButtonAssign>("bFzA3t6muvU");
    lib.Export<&sceUserServiceSetShareDailymotionAccessToken>("B-WW6mNtp2s");
    lib.Export<&sceUserServiceSetShareDailymotionRefreshToken>("OANH5P9lV4I");
    lib.Export<&sceUserServiceSetSharePlayFlags>("CMl8mUJvSf8");

    lib.Export<&sceUserServiceSetSharePlayFramerateHost>("rB70KuquYxs");
    lib.Export<&sceUserServiceSetSharePlayResolutionHost>("BhRxR+R0NFA");
    lib.Export<&sceUserServiceSetShareStatus>("EYvRF1VUpUU");
    lib.Export<&sceUserServiceSetShareStatus2>("II+V6wXKS-E");
    lib.Export<&sceUserServiceSetSystemLoggerHashedAccountId>("5jL7UM+AdbQ");
    lib.Export<&sceUserServiceSetSystemLoggerHashedAccountIdClockType>("tNZY3tIIo0M");
    lib.Export<&sceUserServiceSetSystemLoggerHashedAccountIdParam>("U07X36vgbA0");
    lib.Export<&sceUserServiceSetSystemLoggerHashedAccountIdTtl>("qSgs-wwrlLU");
    lib.Export<&sceUserServiceSetTeamShowAboutTeam>("b6+TytWccPE");
    lib.Export<&sceUserServiceSetThemeBgImageDimmer>("JZ5NzN-TGIQ");
    lib.Export<&sceUserServiceSetThemeBgImageWaveColor>("N4qrFLcXLpY");
    lib.Export<&sceUserServiceSetThemeBgImageZoom>("a41mGTpWvY4");
    lib.Export<&sceUserServiceSetThemeEntitlementId>("ALyjUuyowuI");
    lib.Export<&sceUserServiceSetThemeHomeShareOwner>("jhy6fa5a4k4");
    lib.Export<&sceUserServiceSetThemeTextShadow>("HkuBuYhYaPg");
    lib.Export<&sceUserServiceSetThemeWaveColor>("PKHZK960qZE");
    lib.Export<&sceUserServiceSetTopMenuLimitItem>("f7VSHQHB6Ys");
    lib.Export<&sceUserServiceSetTopMenuNotificationFlag>("Tib8zgDd+V0");
    lib.Export<&sceUserServiceSetTopMenuTutorialFlag>("8Q71i3u9lN0");
    lib.Export<&sceUserServiceSetTraditionalChineseInputType>("ZfUouUx2h8w");
    lib.Export<&sceUserServiceSetUserGroupIndex>("IcM2f5EoRRA");
    lib.Export<&sceUserServiceSetUserGroupName>("QfYasZZPvoQ");
    lib.Export<&sceUserServiceSetUserName>("Jqu2XFr5UvA");
    lib.Export<&sceUserServiceSetUserStatus>("cBgv9pnmunI");
    lib.Export<&sceUserServiceSetVibrationEnabled>("CokWh8qGANk");
    lib.Export<&sceUserServiceSetVoiceRecognitionLastUsedOsk>("z1Uh28yzDzI");
    lib.Export<&sceUserServiceSetVoiceRecognitionTutorialState>("1JNYgwRcANI");
    lib.Export<&sceUserServiceSetVolumeForController>("4nEjiZH1LKM");
    lib.Export<&sceUserServiceSetVolumeForGenericUSB>("bkQ7aNx62Qg");
    lib.Export<&sceUserServiceSetVolumeForMorpheusSidetone>("7EnjUtnAN+o");
    lib.Export<&sceUserServiceSetVolumeForSidetone>("WQ-l-i2gJko");
    lib.Export<&sceUserServiceTerminate>("bwFjS+bX9mA");
    lib.Export<&sceUserServiceUnregisterEventCallback>("spW--yoLQ9o");
    lib.Export<&Func_8AC6DC4168D5FEA5>("isbcQWjV-qU");
    lib.Export<&Func_A6BDC9DFDAFD02B4>("pr3J39r9ArQ");
    lib.Export<&Func_BB9491DFE6B4953C>("u5SR3+a0lTw");
    lib.Export<&Func_D2B814603E7B4477>("0rgUYD57RHc");

    auto& lib_fornptoolkit =
        module.AddLibrary("libSceUserServiceForNpToolkit", 1, "libSceUserService");
    lib_fornptoolkit.Export<&sceUserServiceRegisterEventCallback>("wuI7c7UNk0A");
    lib_fornptoolkit.Export<&sceUserServiceUnregisterEventCallback>("spW--yoLQ9o");

    auto& lib_registereduseridlist =
        module.AddLibrary("libSceUserServiceRegisteredUserIdList", 1, "libSceUserService");
    lib_registereduseridlist.Export<&sceUserServiceGetRegisteredUserIdList>("5EiQCnL2G1Y");
};

} // namespace Libraries::UserService
