// SPDX-FileCopyrightText: Copyright 2025-2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <core/libraries/system/userservice.h>
#include "common/types.h"
#include "core/libraries/rtc/rtc.h"

namespace Libraries {
struct HleModuleDefinition;
}

namespace Libraries::Np::NpTrophy {

constexpr int ORBIS_NP_TROPHY_FLAG_SETSIZE = 128;
constexpr int ORBIS_NP_TROPHY_FLAG_BITS_SHIFT = 5;

constexpr int ORBIS_NP_TROPHY_GAME_TITLE_MAX_SIZE = 128;
constexpr int ORBIS_NP_TROPHY_GAME_DESCR_MAX_SIZE = 1024;
constexpr int ORBIS_NP_TROPHY_GROUP_TITLE_MAX_SIZE = 128;
constexpr int ORBIS_NP_TROPHY_GROUP_DESCR_MAX_SIZE = 1024;
constexpr int ORBIS_NP_TROPHY_NAME_MAX_SIZE = 128;
constexpr int ORBIS_NP_TROPHY_DESCR_MAX_SIZE = 1024;
constexpr int ORBIS_NP_TROPHY_NUM_MAX = 128;
constexpr int ORBIS_NP_TROPHY_GROUP_NUM_MAX = 32;
constexpr int ORBIS_NP_TROPHY_TITLE_ID_MAX_SIZE = 33;

constexpr int ORBIS_NP_TROPHY_INVALID_HANDLE = -1;
constexpr int ORBIS_NP_TROPHY_INVALID_CONTEXT = -1;
constexpr int ORBIS_NP_TROPHY_INVALID_TROPHY_ID = -1;

using OrbisNpTrophyHandle = s32;
using OrbisNpTrophyContext = s32;
using OrbisNpTrophyId = s32;
using OrbisNpTrophyFlagMask = u32;
using OrbisNpTrophyStorageId = u32;

struct OrbisNpTrophyConfig;

struct OrbisNpTrophyTitleId {
    char data[ORBIS_NP_TROPHY_TITLE_ID_MAX_SIZE];
};
static_assert(sizeof(OrbisNpTrophyTitleId) == 0x21);

struct OrbisNpTrophyNumInfo {
    u32 num_platinum;
    u32 num_gold;
    u32 num_silver;
    u32 num_bronze;
};
static_assert(sizeof(OrbisNpTrophyNumInfo) == 0x10);

struct OrbisNpTrophyLocalTrophySummary {
    Libraries::UserService::OrbisUserServiceUserId user_id;
    OrbisNpTrophyNumInfo earned_trophies;
};
static_assert(sizeof(OrbisNpTrophyLocalTrophySummary) == 0x14);

struct OrbisNpTrophyGroupArray {
    u32 flag_bits[1];
};
static_assert(sizeof(OrbisNpTrophyGroupArray) == 0x4);

struct OrbisNpTrophyFlagArray {
    static constexpr int NumMasks = ORBIS_NP_TROPHY_FLAG_SETSIZE >> ORBIS_NP_TROPHY_FLAG_BITS_SHIFT;
    std::array<OrbisNpTrophyFlagMask, NumMasks> flag_bits;
};

void ORBIS_NP_TROPHY_FLAG_ZERO(OrbisNpTrophyFlagArray* p);
void ORBIS_NP_TROPHY_FLAG_SET(int32_t trophyId, OrbisNpTrophyFlagArray* p);
void ORBIS_NP_TROPHY_FLAG_SET_ALL(OrbisNpTrophyFlagArray* p);
void ORBIS_NP_TROPHY_FLAG_CLR(int32_t trophyId, OrbisNpTrophyFlagArray* p);
bool ORBIS_NP_TROPHY_FLAG_ISSET(int32_t trophyId, OrbisNpTrophyFlagArray* p);

struct OrbisNpTrophyData {
    size_t size;
    OrbisNpTrophyId trophy_id;
    bool unlocked;
    u8 reserved[3];
    Rtc::OrbisRtcTick timestamp;
};

using OrbisNpTrophyGrade = s32;
constexpr int ORBIS_NP_TROPHY_GRADE_UNKNOWN = 0;
constexpr int ORBIS_NP_TROPHY_GRADE_PLATINUM = 1;
constexpr int ORBIS_NP_TROPHY_GRADE_GOLD = 2;
constexpr int ORBIS_NP_TROPHY_GRADE_SILVER = 3;
constexpr int ORBIS_NP_TROPHY_GRADE_BRONZE = 4;

using OrbisNpTrophyGroupId = s32;
constexpr int ORBIS_NP_TROPHY_BASE_GAME_GROUP_ID = -1;
constexpr int ORBIS_NP_TROPHY_INVALID_GROUP_ID = -2;

struct OrbisNpTrophyDetails {
    size_t size;
    OrbisNpTrophyId trophy_id;
    OrbisNpTrophyGrade trophy_grade;
    OrbisNpTrophyGroupId group_id;
    bool hidden;
    u8 reserved[3];
    char name[ORBIS_NP_TROPHY_NAME_MAX_SIZE];
    char description[ORBIS_NP_TROPHY_DESCR_MAX_SIZE];
};

struct OrbisNpTrophyGameData {
    size_t size;
    u32 unlocked_trophies;
    u32 unlocked_platinum;
    u32 unlocked_gold;
    u32 unlocked_silver;
    u32 unlocked_bronze;
    u32 progress_percentage;
};

struct OrbisNpTrophyGameDetails {
    size_t size;
    u32 num_groups;
    u32 num_trophies;
    u32 num_platinum;
    u32 num_gold;
    u32 num_silver;
    u32 num_bronze;
    char title[ORBIS_NP_TROPHY_GAME_TITLE_MAX_SIZE];
    char description[ORBIS_NP_TROPHY_GAME_DESCR_MAX_SIZE];
};

struct OrbisNpTrophyGroupData {
    size_t size;
    OrbisNpTrophyGroupId group_id;
    u32 unlocked_trophies;
    u32 unlocked_platinum;
    u32 unlocked_gold;
    u32 unlocked_silver;
    u32 unlocked_bronze;
    u32 progress_percentage;
    uint8_t reserved[4];
};

struct OrbisNpTrophyGroupDetails {
    size_t size;
    OrbisNpTrophyGroupId group_id;
    u32 num_trophies;
    u32 num_platinum;
    u32 num_gold;
    u32 num_silver;
    u32 num_bronze;
    char title[ORBIS_NP_TROPHY_GROUP_TITLE_MAX_SIZE];
    char description[ORBIS_NP_TROPHY_GROUP_DESCR_MAX_SIZE];
};

struct OrbisNpTrophySetInfo {
    OrbisNpTrophyFlagArray platinum;
    OrbisNpTrophyFlagArray gold;
    OrbisNpTrophyFlagArray silver;
    OrbisNpTrophyFlagArray bronze;
};
static_assert(sizeof(OrbisNpTrophySetInfo) == 0x40);

struct OrbisNpTrophyTitleDetails {
    char np_comm_id[12];
    u32 platform;
    OrbisNpTrophyNumInfo defined_trophies;
    u32 num_groups;
    u32 reserved;
    char title[ORBIS_NP_TROPHY_GAME_TITLE_MAX_SIZE];
    char description[ORBIS_NP_TROPHY_GAME_DESCR_MAX_SIZE];
};
static_assert(sizeof(OrbisNpTrophyTitleDetails) == 0x4a8);

struct OrbisNpTrophyConfigGroupDetails {
    OrbisNpTrophyGroupId group_id;
    OrbisNpTrophyNumInfo defined_trophies;
    char title[ORBIS_NP_TROPHY_GROUP_TITLE_MAX_SIZE];
    char description[ORBIS_NP_TROPHY_GROUP_DESCR_MAX_SIZE];
};
static_assert(sizeof(OrbisNpTrophyConfigGroupDetails) == 0x494);

struct OrbisNpTrophyConfigTrophyDetails {
    OrbisNpTrophyId trophy_id;
    OrbisNpTrophyGrade trophy_grade;
    OrbisNpTrophyGroupId group_id;
    char name[ORBIS_NP_TROPHY_NAME_MAX_SIZE];
    char description[ORBIS_NP_TROPHY_DESCR_MAX_SIZE];
    bool hidden;
    u8 reserved[3];
};
static_assert(sizeof(OrbisNpTrophyConfigTrophyDetails) == 0x490);

struct OrbisNpTrophyTitleCommonData {
    OrbisNpTrophyTitleId title_id;
    u8 pad0[3];
    u32 trophy_set_version;
    bool has_group_feature;
    u8 pad1[3];
    OrbisNpTrophyGroupArray group_array;
    OrbisNpTrophyNumInfo defined_trophies;
    OrbisNpTrophySetInfo trophy_set_info;
};
static_assert(sizeof(OrbisNpTrophyTitleCommonData) == 0x80);

struct OrbisNpTrophyTitleUserData {
    OrbisNpTrophyTitleId title_id;
    u8 pad[3];
    OrbisNpTrophyNumInfo earned_trophies;
    u32 progress;
    Rtc::OrbisRtcTick time_last_unlocked;
    Rtc::OrbisRtcTick time_last_synced;
    Rtc::OrbisRtcTick time_last_update;
    Rtc::OrbisRtcTick time_last_update_uc;
};
static_assert(sizeof(OrbisNpTrophyTitleUserData) == 0x58);

struct OrbisNpTrophyGroupCommonData {
    OrbisNpTrophyGroupId group_id;
    OrbisNpTrophySetInfo trophy_set_info;
};
static_assert(sizeof(OrbisNpTrophyGroupCommonData) == 0x44);

struct OrbisNpTrophyGroupUserData {
    OrbisNpTrophyGroupId group_id;
    OrbisNpTrophyNumInfo earned_trophies;
    u32 progress;
    Rtc::OrbisRtcTick time_last_unlocked;
    Rtc::OrbisRtcTick time_last_update;
    Rtc::OrbisRtcTick time_last_update_uc;
};
static_assert(sizeof(OrbisNpTrophyGroupUserData) == 0x30);

struct OrbisNpTrophyCommonData {
    OrbisNpTrophyId trophy_id;
    OrbisNpTrophyGrade trophy_grade;
    OrbisNpTrophyGroupId group_id;
    u8 reserved[20];
    bool hidden;
    u8 pad[3];
};
static_assert(sizeof(OrbisNpTrophyCommonData) == 0x24);

struct OrbisNpTrophyUserData {
    OrbisNpTrophyId trophy_id;
    u32 unlock_attribute;
    Rtc::OrbisRtcTick time_unlocked;
    Rtc::OrbisRtcTick time_unlocked_uc;
    bool unlocked;
    bool visible;
    u8 reserved[6];
};
static_assert(sizeof(OrbisNpTrophyUserData) == 0x20);

struct OrbisNpTrophyUserFileStatus {
    u32 status;
    u32 reserved;
    u64 data_file_revision;
};
static_assert(sizeof(OrbisNpTrophyUserFileStatus) == 0x10);

struct OrbisNpTrophyUserFileInfo {
    u32 title_num;
    u32 sync_req_title_num;
    u32 sync_pending_title_num;
    u32 reserved;
    Rtc::OrbisRtcTick time_last_synced_all;
    Rtc::OrbisRtcTick time_last_synced_installed;
};
static_assert(sizeof(OrbisNpTrophyUserFileInfo) == 0x20);

struct OrbisNpTrophyTitleFileEntryStatus {
    OrbisNpTrophyTitleId title_id;
    u8 pad[3];
    u32 status;
    u32 instsrc_attr;
    u8 instsrc_digest[0x14];
    u64 conf_file_revision;
    u64 data_file_revision;
    u64 trop_info_revision;
    u64 net_trans_file_revision;
    Rtc::OrbisRtcTick time_last_update;
    Rtc::OrbisRtcTick time_last_update_uc;
};
static_assert(sizeof(OrbisNpTrophyTitleFileEntryStatus) == 0x70);

struct OrbisNpTrophyTitleSyncStatus {
    u32 sync_req_num;
    u32 sync_pending_num;
};
static_assert(sizeof(OrbisNpTrophyTitleSyncStatus) == 0x8);

int PS4_SYSV_ABI sceNpTrophyAbortHandle(OrbisNpTrophyHandle handle);
int PS4_SYSV_ABI sceNpTrophyCaptureScreenshot();
s32 PS4_SYSV_ABI sceNpTrophyConfigGetTrophyDetails(const OrbisNpTrophyConfig* config,
                                                   OrbisNpTrophyId trophy_id,
                                                   OrbisNpTrophyConfigTrophyDetails* details);
s32 PS4_SYSV_ABI sceNpTrophyConfigGetTrophyFlagArray(const OrbisNpTrophyConfig* config,
                                                     OrbisNpTrophyFlagArray* flags);
s32 PS4_SYSV_ABI sceNpTrophyConfigGetTrophyGroupArray(const OrbisNpTrophyConfig* config,
                                                      OrbisNpTrophyGroupArray* groups);
s32 PS4_SYSV_ABI sceNpTrophyConfigGetTrophyGroupDetails(const OrbisNpTrophyConfig* config,
                                                        OrbisNpTrophyGroupId group_id,
                                                        OrbisNpTrophyConfigGroupDetails* details);
s32 PS4_SYSV_ABI sceNpTrophyConfigGetTrophySetInfo(const OrbisNpTrophyConfig* config,
                                                   OrbisNpTrophySetInfo* set_info);
s32 PS4_SYSV_ABI sceNpTrophyConfigGetTrophySetInfoInGroup(const OrbisNpTrophyConfig* config,
                                                          OrbisNpTrophyGroupId group_id,
                                                          OrbisNpTrophySetInfo* set_info);
s32 PS4_SYSV_ABI sceNpTrophyConfigGetTrophySetVersion(const OrbisNpTrophyConfig* config,
                                                      u32* version);
s32 PS4_SYSV_ABI sceNpTrophyConfigGetTrophyTitleDetails(const OrbisNpTrophyConfig* config,
                                                        OrbisNpTrophyTitleDetails* details);
bool PS4_SYSV_ABI sceNpTrophyConfigHasGroupFeature(const OrbisNpTrophyConfig* config);
s32 PS4_SYSV_ABI sceNpTrophyCreateContext(OrbisNpTrophyContext* context,
                                          Libraries::UserService::OrbisUserServiceUserId user_id,
                                          u32 service_label, u64 options);
s32 PS4_SYSV_ABI sceNpTrophyCreateHandle(OrbisNpTrophyHandle* handle);
int PS4_SYSV_ABI sceNpTrophyDestroyContext(OrbisNpTrophyContext context);
s32 PS4_SYSV_ABI sceNpTrophyDestroyHandle(OrbisNpTrophyHandle handle);
int PS4_SYSV_ABI sceNpTrophyGetGameIcon(OrbisNpTrophyContext context, OrbisNpTrophyHandle handle,
                                        void* buffer, u64* size);
int PS4_SYSV_ABI sceNpTrophyGetGameInfo(OrbisNpTrophyContext context, OrbisNpTrophyHandle handle,
                                        OrbisNpTrophyGameDetails* details,
                                        OrbisNpTrophyGameData* data);
int PS4_SYSV_ABI sceNpTrophyGetGroupIcon(OrbisNpTrophyContext context, OrbisNpTrophyHandle handle,
                                         OrbisNpTrophyGroupId groupId, void* buffer, u64* size);
int PS4_SYSV_ABI sceNpTrophyGetGroupInfo(OrbisNpTrophyContext context, OrbisNpTrophyHandle handle,
                                         OrbisNpTrophyGroupId groupId,
                                         OrbisNpTrophyGroupDetails* details,
                                         OrbisNpTrophyGroupData* data);
int PS4_SYSV_ABI sceNpTrophyGetTrophyIcon(OrbisNpTrophyContext context, OrbisNpTrophyHandle handle,
                                          OrbisNpTrophyId trophyId, void* buffer, u64* size);
int PS4_SYSV_ABI sceNpTrophyGetTrophyInfo(OrbisNpTrophyContext context, OrbisNpTrophyHandle handle,
                                          OrbisNpTrophyId trophyId, OrbisNpTrophyDetails* details,
                                          OrbisNpTrophyData* data);
s32 PS4_SYSV_ABI sceNpTrophyGetTrophyUnlockState(OrbisNpTrophyContext context,
                                                 OrbisNpTrophyHandle handle,
                                                 OrbisNpTrophyFlagArray* flags, u32* count);
u32 PS4_SYSV_ABI sceNpTrophyGroupArrayGetNum(const OrbisNpTrophyGroupArray* groups);
s32 PS4_SYSV_ABI sceNpTrophyIntAbortHandle(OrbisNpTrophyHandle handle);
int PS4_SYSV_ABI sceNpTrophyIntCheckNetSyncTitles();
s32 PS4_SYSV_ABI sceNpTrophyIntCreateHandle(OrbisNpTrophyHandle* handle);
s32 PS4_SYSV_ABI sceNpTrophyIntDestroyHandle(OrbisNpTrophyHandle handle);
s32 PS4_SYSV_ABI sceNpTrophyIntGetLocalTrophySummary(
    OrbisNpTrophyHandle handle, Libraries::UserService::OrbisUserServiceUserId user_id,
    OrbisNpTrophyLocalTrophySummary* summary);
s32 PS4_SYSV_ABI sceNpTrophyIntGetProgress(OrbisNpTrophyHandle handle, s32* progress);
s32 PS4_SYSV_ABI sceNpTrophyIntGetRunningTitle(OrbisNpTrophyHandle handle,
                                               OrbisNpTrophyTitleId* title_id);
s32 PS4_SYSV_ABI sceNpTrophyIntGetRunningTitles(OrbisNpTrophyHandle handle,
                                                OrbisNpTrophyTitleId* title_ids, s32 max_num,
                                                u32* out_num);
s32 PS4_SYSV_ABI sceNpTrophyIntGetTrpIconByUri(OrbisNpTrophyHandle handle, const char* uri,
                                               void* buffer, u64 buffer_size, u64* out_size);
int PS4_SYSV_ABI sceNpTrophyIntNetSyncTitle();
int PS4_SYSV_ABI sceNpTrophyIntNetSyncTitles();
u32 PS4_SYSV_ABI sceNpTrophyNumInfoGetTotal(const OrbisNpTrophyNumInfo* info);
int PS4_SYSV_ABI sceNpTrophyRegisterContext(OrbisNpTrophyContext context,
                                            OrbisNpTrophyHandle handle, uint64_t options);
void PS4_SYSV_ABI sceNpTrophySetInfoGetTrophyFlagArray(const OrbisNpTrophySetInfo* set_info,
                                                       OrbisNpTrophyFlagArray* flags);
u32 PS4_SYSV_ABI sceNpTrophySetInfoGetTrophyNum(const OrbisNpTrophySetInfo* set_info);
int PS4_SYSV_ABI sceNpTrophyShowTrophyList(OrbisNpTrophyContext context,
                                           OrbisNpTrophyHandle handle);
s32 PS4_SYSV_ABI sceNpTrophySystemAbortHandle(OrbisNpTrophyHandle handle);
s32 PS4_SYSV_ABI sceNpTrophySystemBuildGroupIconUri(const OrbisNpTrophyTitleId* title_id,
                                                    OrbisNpTrophyGroupId group_id, char* uri_buf,
                                                    u64 buf_size);
int PS4_SYSV_ABI sceNpTrophySystemBuildNetTrophyIconUri();
s32 PS4_SYSV_ABI sceNpTrophySystemBuildTitleIconUri(const OrbisNpTrophyTitleId* title_id,
                                                    char* uri_buf, u64 buf_size);
s32 PS4_SYSV_ABI sceNpTrophySystemBuildTrophyIconUri(const OrbisNpTrophyTitleId* title_id,
                                                     OrbisNpTrophyId trophy_id, char* uri_buf,
                                                     u64 buf_size);
int PS4_SYSV_ABI sceNpTrophySystemCheckNetSyncTitles();
s32 PS4_SYSV_ABI sceNpTrophySystemCheckRecoveryRequired(OrbisNpTrophyHandle handle,
                                                        OrbisNpTrophyStorageId storage_id,
                                                        bool* required);
s32 PS4_SYSV_ABI sceNpTrophySystemCloseStorage(OrbisNpTrophyStorageId storage_id);
s32 PS4_SYSV_ABI sceNpTrophySystemCreateContext(
    OrbisNpTrophyContext* context, Libraries::UserService::OrbisUserServiceUserId user_id,
    const OrbisNpTrophyTitleId* title_id, u64 options);
s32 PS4_SYSV_ABI sceNpTrophySystemCreateHandle(OrbisNpTrophyHandle* handle);
int PS4_SYSV_ABI sceNpTrophySystemDbgCtl();
int PS4_SYSV_ABI sceNpTrophySystemDebugLockTrophy();
int PS4_SYSV_ABI sceNpTrophySystemDebugUnlockTrophy();
s32 PS4_SYSV_ABI sceNpTrophySystemDestroyContext(OrbisNpTrophyContext context);
s32 PS4_SYSV_ABI sceNpTrophySystemDestroyHandle(OrbisNpTrophyHandle handle);
void PS4_SYSV_ABI sceNpTrophySystemDestroyTrophyConfig(OrbisNpTrophyConfig* config);
int PS4_SYSV_ABI sceNpTrophySystemGetDbgParam();
int PS4_SYSV_ABI sceNpTrophySystemGetDbgParamInt();
s32 PS4_SYSV_ABI sceNpTrophySystemGetGroupIcon(OrbisNpTrophyHandle handle,
                                               OrbisNpTrophyStorageId storage_id,
                                               OrbisNpTrophyContext context,
                                               OrbisNpTrophyGroupId group_id, void* buffer,
                                               u64 buffer_size, u64* out_size);
s32 PS4_SYSV_ABI sceNpTrophySystemGetLocalTrophySummary(
    OrbisNpTrophyHandle handle, Libraries::UserService::OrbisUserServiceUserId user_id,
    OrbisNpTrophyLocalTrophySummary* summary);
s32 PS4_SYSV_ABI sceNpTrophySystemGetNextTitleFileEntryStatus(
    OrbisNpTrophyHandle handle, OrbisNpTrophyStorageId storage_id, s32 start_index, s32* out_index,
    OrbisNpTrophyTitleFileEntryStatus* status);
s32 PS4_SYSV_ABI sceNpTrophySystemGetProgress(OrbisNpTrophyHandle handle, s32* progress);
s32 PS4_SYSV_ABI sceNpTrophySystemGetTitleFileStatus(OrbisNpTrophyHandle handle,
                                                     OrbisNpTrophyStorageId storage_id,
                                                     OrbisNpTrophyContext context,
                                                     OrbisNpTrophyTitleFileEntryStatus* status);
s32 PS4_SYSV_ABI sceNpTrophySystemGetTitleIcon(OrbisNpTrophyHandle handle,
                                               OrbisNpTrophyStorageId storage_id,
                                               OrbisNpTrophyContext context, void* buffer,
                                               u64 buffer_size, u64* out_size);
s32 PS4_SYSV_ABI sceNpTrophySystemGetTitleSyncStatus(OrbisNpTrophyHandle handle,
                                                     OrbisNpTrophyStorageId storage_id,
                                                     OrbisNpTrophyContext context,
                                                     OrbisNpTrophyTitleSyncStatus* status);
s32 PS4_SYSV_ABI sceNpTrophySystemGetTrophyConfig(OrbisNpTrophyHandle handle,
                                                  OrbisNpTrophyStorageId storage_id,
                                                  OrbisNpTrophyContext context,
                                                  OrbisNpTrophyConfig** config);
s32 PS4_SYSV_ABI sceNpTrophySystemGetTrophyData(OrbisNpTrophyHandle handle,
                                                OrbisNpTrophyStorageId storage_id,
                                                OrbisNpTrophyContext context,
                                                OrbisNpTrophyId trophy_id,
                                                OrbisNpTrophyCommonData* common_data,
                                                OrbisNpTrophyUserData* user_data);
s32 PS4_SYSV_ABI sceNpTrophySystemGetTrophyGroupData(OrbisNpTrophyHandle handle,
                                                     OrbisNpTrophyStorageId storage_id,
                                                     OrbisNpTrophyContext context,
                                                     OrbisNpTrophyGroupId group_id,
                                                     OrbisNpTrophyGroupCommonData* common_data,
                                                     OrbisNpTrophyGroupUserData* user_data);
s32 PS4_SYSV_ABI sceNpTrophySystemGetTrophyIcon(OrbisNpTrophyHandle handle,
                                                OrbisNpTrophyStorageId storage_id,
                                                OrbisNpTrophyContext context,
                                                OrbisNpTrophyId trophy_id, void* buffer,
                                                u64 buffer_size, u64* out_size);
s32 PS4_SYSV_ABI sceNpTrophySystemGetTrophyTitleData(OrbisNpTrophyHandle handle,
                                                     OrbisNpTrophyStorageId storage_id,
                                                     OrbisNpTrophyContext context,
                                                     OrbisNpTrophyTitleCommonData* common_data,
                                                     OrbisNpTrophyTitleUserData* user_data);
s32 PS4_SYSV_ABI sceNpTrophySystemGetTrophyTitleIds(OrbisNpTrophyHandle handle,
                                                    OrbisNpTrophyStorageId storage_id, u32 offset,
                                                    OrbisNpTrophyTitleId* title_ids, s32 max_num,
                                                    u32* out_num);
s32 PS4_SYSV_ABI sceNpTrophySystemGetUserFileInfo(OrbisNpTrophyHandle handle,
                                                  OrbisNpTrophyStorageId storage_id,
                                                  OrbisNpTrophyUserFileInfo* info);
s32 PS4_SYSV_ABI sceNpTrophySystemGetUserFileStatus(OrbisNpTrophyHandle handle,
                                                    OrbisNpTrophyStorageId storage_id,
                                                    OrbisNpTrophyUserFileStatus* status);
s32 PS4_SYSV_ABI sceNpTrophySystemIsServerAvailable(bool* available);
int PS4_SYSV_ABI sceNpTrophySystemNetSyncTitle();
int PS4_SYSV_ABI sceNpTrophySystemNetSyncTitles();
s32 PS4_SYSV_ABI sceNpTrophySystemOpenStorage(
    OrbisNpTrophyHandle handle, Libraries::UserService::OrbisUserServiceUserId user_id, u32 flags,
    u32 tag, u64 options, OrbisNpTrophyStorageId* storage_id);
int PS4_SYSV_ABI sceNpTrophySystemPerformRecovery();
int PS4_SYSV_ABI sceNpTrophySystemRemoveAll();
int PS4_SYSV_ABI sceNpTrophySystemRemoveTitleData();
int PS4_SYSV_ABI sceNpTrophySystemRemoveUserData();
int PS4_SYSV_ABI sceNpTrophySystemSetDbgParam();
int PS4_SYSV_ABI sceNpTrophySystemSetDbgParamInt();
int PS4_SYSV_ABI sceNpTrophyUnlockTrophy(OrbisNpTrophyContext context, OrbisNpTrophyHandle handle,
                                         OrbisNpTrophyId trophyId, OrbisNpTrophyId* platinumId);
bool PS4_SYSV_ABI Func_149656DA81D41C59(s32 err);
bool PS4_SYSV_ABI Func_9F80071876FFA5F6(s32 err);
bool PS4_SYSV_ABI Func_F8EF6F5350A91990(s32 err);
bool PS4_SYSV_ABI Func_FA7A2DD770447552(s32 err);

void RegisterLib(HleModuleDefinition& module);
} // namespace Libraries::Np::NpTrophy