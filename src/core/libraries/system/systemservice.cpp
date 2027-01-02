// SPDX-FileCopyrightText: Copyright 2024-2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <atomic>
#include <cstdlib>
#include <utility>
#include "common/elf_info.h"
#include "common/singleton.h"
#include "core/emulator_settings.h"
#include "core/file_sys/fs.h"
#include "core/libraries/kernel/process.h"
#include "core/libraries/libs.h"
#include "core/libraries/music/music_player_service.h"
#include "core/libraries/system/systemservice.h"
#include "core/libraries/system/systemservice_error.h"
#include "emulator.h"

namespace Libraries::SystemService {

bool g_splash_status{true};
std::queue<OrbisSystemServiceEvent> g_event_queue;
std::mutex g_event_queue_mutex;
s32 g_sdk_version{};

namespace {

std::atomic<u64> application_transitions = 0;
bool application_background = false;
bool application_suspended = false;

void PublishApplicationActivity() {
    const u64 transitions = application_transitions.load(std::memory_order_relaxed);
    if ((application_background || application_suspended) != (transitions % 2 != 0)) {
        application_transitions.store(transitions + 1, std::memory_order_release);
    }
}

} // namespace

ApplicationActivity GetApplicationActivity() {
    const u64 transitions = application_transitions.load(std::memory_order_acquire);
    return {(transitions + 1) / 2, transitions % 2 != 0};
}

void SetApplicationBackground(bool background) {
    std::scoped_lock lock(g_event_queue_mutex);
    application_background = background;
    PublishApplicationActivity();
}

void SetApplicationSuspended(bool suspended) {
    std::scoped_lock lock(g_event_queue_mutex);
    if (std::exchange(application_suspended, suspended) && !suspended) {
        OrbisSystemServiceEvent event{};
        event.event_type = OrbisSystemServiceEventType::OnResume;
        g_event_queue.push(event);
    }
    PublishApplicationActivity();
}

struct ActivationSession {
    s32 handle{};
    OrbisSystemServiceActivationType type{};
    OrbisSystemServiceActivationStatus status{OrbisSystemServiceActivationStatus::None};
};

std::mutex g_activation_mutex;
std::unordered_map<s32, ActivationSession> g_activation_sessions;
s32 g_next_activation_handle{1};

bool g_hevc_activated{true};
bool g_hevc_soft_activated{true};
bool g_mpeg2_activated{true};

static const char* ActivationTypeName(OrbisSystemServiceActivationType type) {
    switch (type) {
    case OrbisSystemServiceActivationType::Mpeg2:
        return "MPEG-2";
    case OrbisSystemServiceActivationType::Hevc:
        return "HEVC";
    case OrbisSystemServiceActivationType::HevcSoft:
        return "HEVC (Software)";
    default:
        return "Unknown";
    }
}

static bool GetCodecActivated(OrbisSystemServiceActivationType type) {
    switch (type) {
    case OrbisSystemServiceActivationType::Mpeg2:
        return g_mpeg2_activated;
    case OrbisSystemServiceActivationType::Hevc:
        return g_hevc_activated;
    case OrbisSystemServiceActivationType::HevcSoft:
        return g_hevc_soft_activated;
    default:
        return true;
    }
}

static void SetCodecActivated(OrbisSystemServiceActivationType type, bool activated) {
    switch (type) {
    case OrbisSystemServiceActivationType::Mpeg2:
        g_mpeg2_activated = activated;
        break;
    case OrbisSystemServiceActivationType::Hevc:
        g_hevc_activated = activated;
        break;
    case OrbisSystemServiceActivationType::HevcSoft:
        g_hevc_soft_activated = activated;
        break;
    default:
        break;
    }
}

bool IsSplashVisible() {
    return EmulatorSettings.IsShowSplash() && g_splash_status;
}

int PS4_SYSV_ABI sceAppMessagingClearEventFlag() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceAppMessagingReceiveMsg() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceAppMessagingSendMsg() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceAppMessagingSendMsgToShellCore() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceAppMessagingSendMsgToShellUI() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceAppMessagingSetEventFlag() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceAppMessagingTryGetEventFlag() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceAppMessagingTryReceiveMsg() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI Func_C8E899ABEF7F64C4() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI Func_F74BA759B9C8D2A1() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceLncUtilAcquireCpuBudgetOfExtraAudioDevices() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceLncUtilAcquireCpuBudgetOfImeForBigApp() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceLncUtilAcquireCpuBudgetOfInGameStore() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceLncUtilActivateCdlg() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceLncUtilAddLocalProcess() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceLncUtilBlockAppSuspend() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceLncUtilBlockingGetEventForDaemon() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceLncUtilContinueApp() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceLncUtilCrashSyscore() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceLncUtilDeactivateCdlg() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceLncUtilDeclareReadyForSuspend() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceLncUtilDisableSuspendNotification() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceLncUtilEnableSuspendNotification() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceLncUtilFinishSpecialResume() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceLncUtilForceKillApp() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceLncUtilForceKillLocalProcess() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceLncUtilGetApp0DirPath() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceLncUtilGetAppCategory() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceLncUtilGetAppFocusedAppStatus() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceLncUtilGetAppId() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceLncUtilGetAppIdOfBigApp() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceLncUtilGetAppIdOfMiniApp() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceLncUtilGetAppLaunchedUser() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceLncUtilGetAppStatus() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceLncUtilGetAppStatusListForShellUIReboot() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceLncUtilGetAppTitleId() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceLncUtilGetAppType() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceLncUtilGetCdlgExec() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceLncUtilGetCoredumpState() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceLncUtilGetDbgExecutablePath() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceLncUtilGetEventForDaemon() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceLncUtilGetEventForShellUI() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceLncUtilGetGpuCrashFullDumpAppStatus() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceLncUtilGetLocalProcessStatusList() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceLncUtilGetParentSocket() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceLncUtilGetResultKillApp() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceLncUtilGetResultLaunchAppByTitleId() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceLncUtilInitialize() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceLncUtilIsActiveCdlg() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceLncUtilIsAppLaunched() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceLncUtilIsAppSuspended() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceLncUtilIsCpuBudgetOfExtraAudioDevicesAvailable() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceLncUtilIsPs2Emu() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceLncUtilIsShellUiFgAndGameBgCpuMode() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceLncUtilKickCoredumpOnlyProcMem() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceLncUtilKillApp() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceLncUtilKillAppWithReason() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceLncUtilKillLocalProcess() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceLncUtilLaunchApp() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceLncUtilLoadExec() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceLncUtilNotifyCoredumpRequestEnd() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceLncUtilNotifyCoredumpRequestProgress() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceLncUtilNotifyVshReady() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceLncUtilRaiseException() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceLncUtilRaiseExceptionLocalProcess() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceLncUtilRegisterCdlgSharedMemoryName() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceLncUtilRegisterDaemon() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceLncUtilRegisterShellUI() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceLncUtilReleaseCpuBudgetOfExtraAudioDevices() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceLncUtilReleaseCpuBudgetOfImeForBigApp() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceLncUtilReleaseCpuBudgetOfInGameStore() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceLncUtilResumeApp() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceLncUtilResumeLocalProcess() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceLncUtilSetAppFocus() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceLncUtilSetCdlgExec() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceLncUtilSetControllerFocus() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceLncUtilSetControllerFocusPermission() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceLncUtilStartKillApp() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceLncUtilStartLaunchAppByTitleId() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceLncUtilSuspendApp() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceLncUtilSuspendBackgroundApp() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceLncUtilSuspendLocalProcess() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceLncUtilSystemSuspend() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceLncUtilTerminate() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceLncUtilTryBlockAppSuspend() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceLncUtilUnblockAppSuspend() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceLncUtilUnregisterCdlgSharedMemoryName() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceLncUtilUnregisterDaemon() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceLncUtilUnregisterShellUI() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemServiceActivateHevcSoft() {
    return sceShellCoreUtilActivateRecordActivation(OrbisSystemServiceActivationType::HevcSoft);
}

int PS4_SYSV_ABI sceSystemServiceActivateHevcSoftAbort(int handle) {
    if (handle <= 0) {
        return ORBIS_SYSTEM_SERVICE_ERROR_PARAMETER;
    }
    return sceShellCoreUtilActivateAbort(handle);
}

int PS4_SYSV_ABI sceSystemServiceActivateHevcSoftGetStatus(int handle, int* status, int* result) {
    if (handle <= 0 || !status || !result) {
        return ORBIS_SYSTEM_SERVICE_ERROR_PARAMETER;
    }
    return sceShellCoreUtilActivateGetStatus(handle, status, result);
}

int PS4_SYSV_ABI sceSystemServiceActivateHevcSoftInit(int* handle) {
    if (!handle) {
        return ORBIS_SYSTEM_SERVICE_ERROR_PARAMETER;
    }
    return sceShellCoreUtilActivateInit(OrbisSystemServiceActivationType::HevcSoft, handle);
}

int PS4_SYSV_ABI sceSystemServiceActivateHevcSoftIsActivated(bool* is_activated) {
    if (!is_activated) {
        return ORBIS_SYSTEM_SERVICE_ERROR_PARAMETER;
    }
    return sceShellCoreUtilActivateIsActivated(OrbisSystemServiceActivationType::HevcSoft,
                                               is_activated);
}

int PS4_SYSV_ABI sceSystemServiceActivateHevcSoftStart(int handle) {
    if (handle <= 0) {
        return ORBIS_SYSTEM_SERVICE_ERROR_PARAMETER;
    }
    return sceShellCoreUtilActivateStartAsync(handle);
}

int PS4_SYSV_ABI sceSystemServiceActivateHevcSoftTerm(int handle) {
    if (handle <= 0) {
        return ORBIS_SYSTEM_SERVICE_ERROR_PARAMETER;
    }
    return sceShellCoreUtilActivateTerm(handle);
}

int PS4_SYSV_ABI sceShellCoreUtilAccessibilityZoomLock() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilAccessibilityZoomUnlock() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilAcquireBgmCpuBudget() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilAcquireRemotePlayCpuBudget() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilAcquireSharePlayCpuBudget() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilActivateAbort(int handle) {
    if (handle <= 0) {
        LOG_ERROR(Lib_SystemService, "invalid handle {}", handle);
        return ORBIS_SYSTEM_SERVICE_ERROR_PARAMETER;
    }
    std::scoped_lock lock{g_activation_mutex};
    auto it = g_activation_sessions.find(handle);
    if (it == g_activation_sessions.end()) {
        LOG_ERROR(Lib_SystemService, "invalid handle {}", handle);
        return ORBIS_SYSTEM_SERVICE_ERROR_PARAMETER;
    }
    it->second.status = OrbisSystemServiceActivationStatus::Failed;
    LOG_DEBUG(Lib_SystemService, "Activation Abort: handle {}", handle);
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilActivateGetStatus(int handle, int* status, int* result) {
    if (handle <= 0 || !status || !result) {
        LOG_ERROR(Lib_SystemService, "invalid parameters");
        return ORBIS_SYSTEM_SERVICE_ERROR_PARAMETER;
    }
    std::scoped_lock lock{g_activation_mutex};
    auto it = g_activation_sessions.find(handle);
    if (it == g_activation_sessions.end()) {
        LOG_ERROR(Lib_SystemService, "invalid handle {}", handle);
        return ORBIS_SYSTEM_SERVICE_ERROR_PARAMETER;
    }
    *status = static_cast<int>(it->second.status);
    *result = ORBIS_OK;
    LOG_TRACE(Lib_SystemService, "Activation GetStatus: handle {}, status {}", handle, *status);
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilActivateInit(OrbisSystemServiceActivationType type, int* handle) {
    if (!handle) {
        LOG_ERROR(Lib_SystemService, "handle pointer is null");
        return ORBIS_SYSTEM_SERVICE_ERROR_PARAMETER;
    }
    std::scoped_lock lock{g_activation_mutex};
    const s32 new_handle = g_next_activation_handle++;
    g_activation_sessions[new_handle] = ActivationSession{
        .handle = new_handle,
        .type = type,
        .status = OrbisSystemServiceActivationStatus::Processing,
    };
    *handle = new_handle;
    LOG_DEBUG(Lib_SystemService, "Activation Init: codec {}, handle {}", ActivationTypeName(type),
              new_handle);
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilActivateIsActivated(OrbisSystemServiceActivationType type,
                                                     bool* is_activated) {
    if (!is_activated) {
        LOG_ERROR(Lib_SystemService, "is_activated pointer is null");
        return ORBIS_SYSTEM_SERVICE_ERROR_PARAMETER;
    }
    std::scoped_lock lock{g_activation_mutex};
    *is_activated = GetCodecActivated(type);
    LOG_TRACE(Lib_SystemService, "Activation IsActivated: codec {}, is_activated {}",
              ActivationTypeName(type), *is_activated);
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilActivateRecordActivation(OrbisSystemServiceActivationType type) {
    LOG_INFO(Lib_SystemService, "Codec {} recorded as activated", ActivationTypeName(type));
    std::scoped_lock lock{g_activation_mutex};
    SetCodecActivated(type, true);
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilActivateStart(int handle) {
    if (handle <= 0) {
        LOG_ERROR(Lib_SystemService, "invalid handle {}", handle);
        return ORBIS_SYSTEM_SERVICE_ERROR_PARAMETER;
    }
    std::scoped_lock lock{g_activation_mutex};
    auto it = g_activation_sessions.find(handle);
    if (it == g_activation_sessions.end()) {
        LOG_ERROR(Lib_SystemService, "invalid handle {}", handle);
        return ORBIS_SYSTEM_SERVICE_ERROR_PARAMETER;
    }
    it->second.status = OrbisSystemServiceActivationStatus::Activated;
    SetCodecActivated(it->second.type, true);
    LOG_INFO(Lib_SystemService, "Codec {} activated (handle {})",
             ActivationTypeName(it->second.type), handle);
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilActivateStartAsync(int handle) {
    return sceShellCoreUtilActivateStart(handle);
}

int PS4_SYSV_ABI sceShellCoreUtilActivateTerm(int handle) {
    if (handle <= 0) {
        LOG_ERROR(Lib_SystemService, "invalid handle {}", handle);
        return ORBIS_SYSTEM_SERVICE_ERROR_PARAMETER;
    }
    std::scoped_lock lock{g_activation_mutex};
    auto it = g_activation_sessions.find(handle);
    if (it == g_activation_sessions.end()) {
        LOG_ERROR(Lib_SystemService, "invalid handle {}", handle);
        return ORBIS_SYSTEM_SERVICE_ERROR_PARAMETER;
    }
    g_activation_sessions.erase(it);
    LOG_DEBUG(Lib_SystemService, "Activation Term: handle {}", handle);
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilChangeRunLevel() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilChangeToStaffModeForIDU() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilCheckerAbort() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilCleanupCrashReport() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilClearAppData() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilClearPsnAccountInfo() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilCrashReportRequestCancel() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilDeclareBeginOfExternalStorageAppMove() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilDeclareEndOfExternalStorageAppMove() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilDeleteDiscInstalledTitleWorkaroundFile() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilDeleteDownloadedHidConfigFile() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilDeleteDownloadedNetEvConfigFile() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilDeleteDownloadedTitleWorkaroundFile() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilDeleteSmrHddDummyData() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilDoFsck() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilDownloadHidConfigFileFromServer() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilDownloadNetEvConfigFileFromServer() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilDownloadTitleWorkaroundFileFromServer() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilEnterPowerLockSection() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilExecuteCrashReport() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilExfatFormatExternalHdd() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilExitMiniApp() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilExitMiniAppWithValue() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilFillUpSpaceOnSmrHdd() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilFormatExternalHdd() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilFormatHddForRestore() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilFreeUpSpaceOnSmrHdd() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilGetAppData() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilGetAppEnableTTS() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilGetAppEnterButtonAssign() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilGetAppLaunchedParamInt() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilGetAppLaunchedParamIntByBudgetType() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilGetAppLaunchedParamString() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilGetAppLaunchedParamStringByBudgetType() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilGetAppLaunchTypeInfo() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilGetAutoPowerDownRemainingSeconds() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilGetBasicProductShape() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilGetCheckerString() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilGetCheckerStringEx() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilGetCloudClientStatus() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilGetCrashReportCoreFileSetSize() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilGetCrashReportFilterInfoStart() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilGetCrashReportInfoForBoot() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilGetCrashReportInfoForBootStart() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilGetCrashReportInfoStart() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreutilGetCrashReportProcessInformation() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilGetCrashReportResult() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilGetCrashReportStatus() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilGetCrashReportUploadStatus() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilGetDeviceIndexBehavior() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilGetDeviceIndexBehaviorWithTimeout() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilGetEffectiveTotalSizeOfUserPartition() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilGetFreeSizeOfAvContentsTmp() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilGetFreeSizeOfUserPartition() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilGetFsckProgress() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilGetGameLiveStreamingStatus() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilGetGnmCompositorOnScreenProfilerFlag() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilGetGpuLoadEmulationMode() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilGetGpuLoadEmulationModeByAppId() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilGetHidConfigFileInfoString() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilGetHidConfigFileString() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilGetHidConfigName() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilGetHidConfigNum() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilGetIDUMode() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilGetImposeMenuFlagForPs2Emu() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilGetManifestFileStatus() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilGetNeedSizeOfAppContent() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilGetNetEvConfigFileInfoString() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilGetOptimizationStatus() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilGetOutOfVrPlayZoneWarning() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilGetPapcGamePcl() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilGetPbtcUserInfoList() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilGetPlatformPrivacyDefinitionEventData() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilGetPlatformPrivacySetting() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilGetProgressOfFormatExternalHdd() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilGetProgressOfFsck() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilGetPsnAccountInfo() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilGetPsStoreIconLayout() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilGetPsStoreIconState() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilGetRegion() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilGetRemotePlayStatus() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilGetRunLevel() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilGetSharePlayStatus() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilGetShellUIVMStats() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilGetSmrHddInfoString() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilGetSocialScreenStatus() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilGetSplashScreenState() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilGetSupportSiteURL() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilGetSuspendConfirmationDialogFlag() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilGetSystemBGState() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilGetSystemBGWaveColor() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilGetSystemBGWaveState() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilGetTitleWorkaroundFileInfoString() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilGetTitleWorkaroundFileString() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilGetUIStatus() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilGetUserFocus() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilGetUserIdOfMorpheusUser() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilGetVersionNumberOfCameraCalibrationData() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilGoBackToKratosCurrentSessionGame() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilHideBlocksFromUser() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilIncrementVersionNumberOfCameraCalibrationData() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilIsAccessibilityZoomLocked() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilIsBgmCpuBudgetAcquired() {
    LOG_DEBUG(Lib_SystemService, "called");
    return 1;
}

int PS4_SYSV_ABI sceShellCoreUtilIsBgmCpuBudgetAvailable() {
    LOG_DEBUG(Lib_SystemService, "called");
    return 1;
}

int PS4_SYSV_ABI sceShellCoreUtilIsBgmPlaying() {
    LOG_DEBUG(Lib_SystemService, "called");
    return Libraries::MusicPlayerService::IsBgmPlaying() ? 1 : 0;
}

int PS4_SYSV_ABI sceShellCoreUtilIsExternalStorageAppMoveInProgress() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilIsEyeToEyeDistanceAdjusted() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilIsGameLiveStreamingOnAir() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilIsImposeScreenOverlaid() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilIsInSystemSuspendBlackList() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilIsInternalKratosUser() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilIsKilledOrSuspendedByLogout() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilIsNeededCrashReport() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilIsPowerSaveAlertRequested() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilIsRemotePlayCpuBudgetAcquired() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilIsScreenSaverOn() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilIsSharePlayCpuBudgetAcquired() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilIsShowCrashReport() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilIsTemperatureDanger() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilIsTitleWorkaroundEnabled() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilIsUsbMassStorageMounted() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilLaunchByUri() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilLeavePowerLockSection() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilLog() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilMakeManifestFile() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilMountAppRight() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilMountDownloadDataForShellUI() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilMountHddForBackup() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilMountHddForRestore() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilNavigateToAnotherApp() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilNavigateToGoHome() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilNavigateToLaunchedApp() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilNotificationCancelForIDU() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilNotificationRequestedForIDU() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilNotifyBgmCoreTermination() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilNotifyFarsightUIDone() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilNotifyFsReadError() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilNotifyPsnAccountInfoReceived() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilNotifyYouTubeAccountLinkStatusChanged() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilPfAuthClientConsoleTokenClearCache() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilPostActivityForPsNow() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilPostErrorLog() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilPostLaunchConfirmResult() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilPostPsmEventToShellUI() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilPreNotifyOfGameLiveStreaming() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilPreNotifyOfRemotePlay() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilPreNotifyOfSharePlay() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilReleaseBgmCpuBudget() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilReleaseRemotePlayCpuBudget() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilReleaseSharePlayCpuBudget() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilReportSessionErrorToGaikaiController() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilReportUnexpectedFatalErrorToSystemTelemetry() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilRequestCameraCalibration() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilRequestEjectDevice() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilRequestRebootApp() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilRequestShutdown() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilResetAutoPowerDownTimer() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilResetBgdcConfig() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilSetAppData() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilSetBgmProhibition() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilSetDeviceIndexBehavior() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilSetGameLiveStreamingOnAirFlag() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilSetGameLiveStreamingStatus() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilSetGnmCompositorOnScreenProfilerFlag() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilSetGpuLoadEmulationMode() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilSetGpuLoadEmulationModeByAppId() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilSetIDUMode() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilSetImposeStatusFlag() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilSetPsStoreIconLayout() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilSetPsStoreIconState() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilSetRemotePlayStatus() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilSetSharePlayStatus() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilSetSkipUpdateCheck() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilSetSocialScreenStatus() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilSetSplashScreenState() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilSetSystemBGState() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilSetSystemBGWaveColor() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilSetSystemBGWaveState() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilSetUIStatus() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilSetUserFocus() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilShowCriticalErrorDialog() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilShowErrorDialog() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilShowErrorDialogWithFormatArgs() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilShowErrorDialogWithParam() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilShowPsUnderLockIndicator() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilSignalUserInput() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilStartOptimization() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilStartPsNowGame() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilStopOptimization() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilStopPsNowGame() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilTestBusTransferSpeed() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilTickHeartBeat() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilTriggerPapcRecalculation() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilTriggerPapcUpdate() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilTurnOffScreenSaver() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilUnmountAppRight() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilUnmountDownloadDataForShellUI() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilUnmountHddForBackup() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilUnmountHddForRestore() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilWriteSmrHddDummyData() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilNpDebugSpecialNotification() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI Func_6D43644F75C38346() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI Func_739FB849CB28F445() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI Func_B20628FF35C74111() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemServiceAddLocalProcessForJvm() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemServiceGetParentSocketForJvm() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemServiceKillLocalProcessForJvm() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemServiceAcquireFb0() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemServiceAddLocalProcess() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemServiceAddLocalProcessForPsmKit() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemServiceChangeAcpClock() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemServiceChangeCpuClock() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemServiceChangeGpuClock() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemServiceChangeMemoryClock() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemServiceChangeMemoryClockToBaseMode() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemServiceChangeMemoryClockToDefault() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemServiceChangeMemoryClockToMultiMediaMode() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemServiceChangeNumberOfGpuCu() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemServiceChangeSamuClock() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemServiceChangeUvdClock() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemServiceChangeVceClock() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemServiceDisableMusicPlayer() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemServiceDisablePersonalEyeToEyeDistanceSetting() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemServiceDisableSuspendConfirmationDialog() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemServiceEnablePersonalEyeToEyeDistanceSetting() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemServiceEnableSuspendConfirmationDialog() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemServiceGetAppFocusedAppStatus() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemServiceGetAppIdOfBigApp() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemServiceGetAppIdOfMiniApp() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemServiceGetAppStatus() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemServiceGetAppType() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI
sceSystemServiceGetDisplaySafeAreaInfo(OrbisSystemServiceDisplaySafeAreaInfo* info) {
    LOG_DEBUG(Lib_SystemService, "called");
    if (info == nullptr) {
        LOG_ERROR(Lib_SystemService, "OrbisSystemServiceDisplaySafeAreaInfo is null");
        return ORBIS_SYSTEM_SERVICE_ERROR_PARAMETER;
    }
    info->ratio = 1.0f;
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemServiceGetEventForDaemon() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemServiceGetGpuLoadEmulationMode() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemServiceGetHdrToneMapLuminance() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemServiceGetLocalProcessStatusList() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemServiceGetParentSocket() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemServiceGetParentSocketForPsmKit() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemServiceGetPSButtonEvent() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemServiceGetRenderingMode() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceSystemServiceGetStatus(OrbisSystemServiceStatus* status) {
    LOG_TRACE(Lib_SystemService, "called");
    if (status == nullptr) {
        LOG_ERROR(Lib_SystemService, "OrbisSystemServiceStatus is null");
        return ORBIS_SYSTEM_SERVICE_ERROR_PARAMETER;
    }

    std::lock_guard<std::mutex> lock(g_event_queue_mutex);
    status->event_num = static_cast<s32>(g_event_queue.size());
    status->is_system_ui_overlaid = false;
    status->is_in_background_execution = GetApplicationActivity().background;
    status->is_cpu_mode7_cpu_normal =
        Core::GetGuestCompiledSdkVersion() >= static_cast<s32>(Common::ElfInfo::FW_300) &&
        Kernel::sceKernelGetCpumode() == 5;
    status->is_game_live_streaming_on_air = false;
    status->is_out_of_vr_play_area = false;
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemServiceGetTitleWorkaroundInfo() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemServiceGetVersionNumberOfCameraCalibrationData() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceSystemServiceHideSplashScreen() {
    LOG_INFO(Lib_SystemService, "called");
    g_splash_status = false;
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemServiceIsAppSuspended() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemServiceIsBgmPlaying() {
    LOG_DEBUG(Lib_SystemService, "called");
    return Libraries::MusicPlayerService::IsBgmPlaying() ? 1 : 0;
}

int PS4_SYSV_ABI sceSystemServiceIsEyeToEyeDistanceAdjusted() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemServiceIsScreenSaverOn() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemServiceIsShellUiFgAndGameBgCpuMode() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemServiceKillApp() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemServiceKillLocalProcess() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemServiceKillLocalProcessForPsmKit() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemServiceLaunchApp() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemServiceLaunchEventDetails() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemServiceLaunchTournamentList() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemServiceLaunchTournamentsTeamProfile() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemServiceLaunchWebBrowser() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemServiceLoadExec(const char* path, const char* argv[]) {
    LOG_DEBUG(Lib_SystemService, "called");
    auto emu = Common::Singleton<Core::Emulator>::Instance();
    auto mnt = Common::Singleton<Core::FileSys::MntPoints>::Instance();
    // Validate through the mount stack so archive-backed targets resolve.
    if (!mnt->Exists(std::string_view(path))) {
        LOG_INFO(Lib_SystemService, "Restart called with invalid file '{}', exiting.", path);
        std::quick_exit(0);
    }
    std::filesystem::path exec_path;
    if (auto handle = mnt->Open(std::string_view(path), /*writable=*/false)) {
        if (auto host = handle->GetHostPath(); host.has_value()) {
            exec_path = *host;
        } else {
            exec_path = std::filesystem::path(std::string_view(path));
        }
    } else {
        exec_path = mnt->GetHostPath(std::string_view(path));
    }
    std::vector<std::string> args;
    if (argv != nullptr) {
        for (const char** ptr = argv; *ptr != nullptr; ptr++) {
            args.push_back(std::string(*ptr));
        }
    }
    emu->Restart(exec_path, args);
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemServiceNavigateToAnotherApp() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemServiceNavigateToGoBack() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemServiceNavigateToGoBackWithValue() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemServiceNavigateToGoHome() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceSystemServiceParamGetInt(OrbisSystemServiceParamId param_id, int* value) {
    // TODO this probably should be stored in config for UI configuration
    LOG_DEBUG(Lib_SystemService, "called param_id {}", u32(param_id));
    if (value == nullptr) {
        LOG_ERROR(Lib_SystemService, "value is null");
        return ORBIS_SYSTEM_SERVICE_ERROR_PARAMETER;
    }
    switch (param_id) {
    case OrbisSystemServiceParamId::Lang: {
        s32 lang = EmulatorSettings.GetConsoleLanguage();
        if (lang == 0x15 && g_sdk_version < Common::ElfInfo::FW_200) {
            lang = 0x12;
        }
        if (lang == 0x16 && g_sdk_version < Common::ElfInfo::FW_250) {
            lang = 2;
        }
        if ((lang >= 0x17 && lang <= 0x1a) && g_sdk_version < Common::ElfInfo::FW_500) {
            lang = 0x12;
        }
        if ((lang >= 0x1b && lang <= 0x1d) && g_sdk_version < Common::ElfInfo::FW_500) {
            lang = 1;
        }
        if (lang == 0x1e && g_sdk_version < Common::ElfInfo::FW_1000) {
            lang = 0x12;
        }
        *value = lang;
        break;
    }
    case OrbisSystemServiceParamId::DateFormat:
        *value = u32(OrbisSystemParamDateFormat::FmtDDMMYYYY);
        break;
    case OrbisSystemServiceParamId::TimeFormat:
        *value = u32(OrbisSystemParamTimeFormat::Fmt24Hour);
        break;
    case OrbisSystemServiceParamId::TimeZone: {
#ifdef _WIN32
        _tzset();
        *value = -static_cast<int>(_timezone / 60);
#else
        time_t t = time(nullptr);
        struct tm tm_val;
        localtime_r(&t, &tm_val);
        long dst_sec = (tm_val.tm_isdst > 0) ? 3600 : 0;
        long standard_offset_sec = tm_val.tm_gmtoff - dst_sec;
        *value = static_cast<int>(standard_offset_sec / 60);
#endif
        break;
    }
    case OrbisSystemServiceParamId::Summertime: {
        time_t t = time(nullptr);
        struct tm tm_val;
#ifdef _WIN32
        localtime_s(&tm_val, &t);
#else
        localtime_r(&t, &tm_val);
#endif
        *value = (tm_val.tm_isdst > 0) ? 1 : 0;
        break;
    }
    case OrbisSystemServiceParamId::GameParentalLevel:
        *value = u32(OrbisSystemParamGameParentalLevel::Off);
        break;
    case OrbisSystemServiceParamId::EnterButtonAssign:
        *value = u32(EmulatorSettings.IsCircleEnter() ? OrbisSystemParamEnterButtonAssign::Circle
                                                      : OrbisSystemParamEnterButtonAssign::Cross);
        break;
    case OrbisSystemServiceParamId::ClosedCaptionDisplay:
    case OrbisSystemServiceParamId::ClosedCaptionEnabled:
    case OrbisSystemServiceParamId::ClosedCaptionTextSize:
    case OrbisSystemServiceParamId::ClosedCaptionFont:
    case OrbisSystemServiceParamId::ClosedCaptionTextColor:
    case OrbisSystemServiceParamId::ClosedCaptionTextOpacity:
    case OrbisSystemServiceParamId::ClosedCaptionEdgeType:
    case OrbisSystemServiceParamId::ClosedCaptionEdgeColor:
    case OrbisSystemServiceParamId::ClosedCaptionBackgroundColor:
    case OrbisSystemServiceParamId::ClosedCaptionBackgroundOpacity:
    case OrbisSystemServiceParamId::ClosedCaptionWindowColor:
    case OrbisSystemServiceParamId::ClosedCaptionWindowOpacity:
    case OrbisSystemServiceParamId::AccessibilityHighContrast:
    case OrbisSystemServiceParamId::AccessibilityInvertColors:
    case OrbisSystemServiceParamId::AccessibilityLargeText:
    case OrbisSystemServiceParamId::AccessibilityBoldText:
    case OrbisSystemServiceParamId::AccessibilityZoom:
    case OrbisSystemServiceParamId::CustomButtonAssignments:
        *value = 0;
        break;
    default:
        LOG_ERROR(Lib_SystemService, "param_id {} unsupported!", u32(param_id));
        *value = 0;
    }

    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemServiceParamGetString() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemServicePowerTick() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemServiceRaiseExceptionLocalProcess() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceSystemServiceReceiveEvent(OrbisSystemServiceEvent* event) {
    LOG_TRACE(Lib_SystemService, "called");
    if (event == nullptr) {
        return ORBIS_SYSTEM_SERVICE_ERROR_PARAMETER;
    }

    std::lock_guard<std::mutex> lock(g_event_queue_mutex);
    if (g_event_queue.empty()) {
        return ORBIS_SYSTEM_SERVICE_ERROR_NO_EVENT;
    }

    *event = g_event_queue.front();
    g_event_queue.pop();
    LOG_DEBUG(Lib_SystemService, "delivered event type={:#x} ({} still queued)",
              static_cast<u32>(event->event_type), g_event_queue.size());
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemServiceReenableMusicPlayer() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemServiceRegisterDaemon() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemServiceReleaseFb0() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemServiceReportAbnormalTermination() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemServiceRequestCameraCalibration() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemServiceRequestToChangeRenderingMode() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemServiceResumeLocalProcess() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemServiceSetControllerFocusPermission() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemServiceSetGpuLoadEmulationMode() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemServiceSetOutOfVrPlayAreaFlag() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemServiceSetOutOfVrPlayZoneWarning() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemServiceShowControllerSettings() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemServiceShowDisplaySafeAreaSettings() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemServiceShowEyeToEyeDistanceSetting() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemServiceSuspendBackgroundApp() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemServiceSuspendLocalProcess() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemServiceTickVideoPlayback() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemServiceTurnOffScreenSaver() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI Func_9031A344CB540F1A() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI Func_A9D4CF2568EAB837() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemServiceLaunchWebApp() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemServicePushEventToWebApp() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemServiceGetDbgExecutablePath() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemServiceActivateHevc() {
    return sceShellCoreUtilActivateRecordActivation(OrbisSystemServiceActivationType::Hevc);
}

int PS4_SYSV_ABI sceSystemServiceActivateHevcAbort(int handle) {
    if (handle <= 0) {
        return ORBIS_SYSTEM_SERVICE_ERROR_PARAMETER;
    }
    return sceShellCoreUtilActivateAbort(handle);
}

int PS4_SYSV_ABI sceSystemServiceActivateHevcGetStatus(int handle, int* status, int* result) {
    if (handle <= 0 || !status || !result) {
        return ORBIS_SYSTEM_SERVICE_ERROR_PARAMETER;
    }
    return sceShellCoreUtilActivateGetStatus(handle, status, result);
}

int PS4_SYSV_ABI sceSystemServiceActivateHevcInit(int* handle) {
    if (!handle) {
        return ORBIS_SYSTEM_SERVICE_ERROR_PARAMETER;
    }
    return sceShellCoreUtilActivateInit(OrbisSystemServiceActivationType::Hevc, handle);
}

int PS4_SYSV_ABI sceSystemServiceActivateHevcIsActivated(bool* is_activated) {
    if (!is_activated) {
        return ORBIS_SYSTEM_SERVICE_ERROR_PARAMETER;
    }
    return sceShellCoreUtilActivateIsActivated(OrbisSystemServiceActivationType::Hevc,
                                               is_activated);
}

int PS4_SYSV_ABI sceSystemServiceActivateHevcStart(int handle) {
    if (handle <= 0) {
        return ORBIS_SYSTEM_SERVICE_ERROR_PARAMETER;
    }
    return sceShellCoreUtilActivateStartAsync(handle);
}

int PS4_SYSV_ABI sceSystemServiceActivateHevcTerm(int handle) {
    if (handle <= 0) {
        return ORBIS_SYSTEM_SERVICE_ERROR_PARAMETER;
    }
    return sceShellCoreUtilActivateTerm(handle);
}

int PS4_SYSV_ABI sceSystemServiceActivateMpeg2Abort(int handle) {
    if (handle <= 0) {
        return ORBIS_SYSTEM_SERVICE_ERROR_PARAMETER;
    }
    return sceShellCoreUtilActivateAbort(handle);
}

int PS4_SYSV_ABI sceSystemServiceActivateMpeg2GetStatus(int handle, int* status, int* result) {
    if (handle <= 0 || !status || !result) {
        return ORBIS_SYSTEM_SERVICE_ERROR_PARAMETER;
    }
    return sceShellCoreUtilActivateGetStatus(handle, status, result);
}

int PS4_SYSV_ABI sceSystemServiceActivateMpeg2Init(int* handle) {
    if (!handle) {
        return ORBIS_SYSTEM_SERVICE_ERROR_PARAMETER;
    }
    return sceShellCoreUtilActivateInit(OrbisSystemServiceActivationType::Mpeg2, handle);
}

int PS4_SYSV_ABI sceSystemServiceActivateMpeg2IsActivated(bool* is_activated) {
    if (!is_activated) {
        return ORBIS_SYSTEM_SERVICE_ERROR_PARAMETER;
    }
    return sceShellCoreUtilActivateIsActivated(OrbisSystemServiceActivationType::Mpeg2,
                                               is_activated);
}

int PS4_SYSV_ABI sceSystemServiceActivateMpeg2Start(int handle) {
    if (handle <= 0) {
        return ORBIS_SYSTEM_SERVICE_ERROR_PARAMETER;
    }
    return sceShellCoreUtilActivateStartAsync(handle);
}

int PS4_SYSV_ABI sceSystemServiceActivateMpeg2Term(int handle) {
    if (handle <= 0) {
        return ORBIS_SYSTEM_SERVICE_ERROR_PARAMETER;
    }
    return sceShellCoreUtilActivateTerm(handle);
}

int PS4_SYSV_ABI sceSystemStateMgrCancelShutdownTimer() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemStateMgrEnterMediaPlaybackMode() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemStateMgrEnterStandby() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemStateMgrExtendShutdownTimer() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemStateMgrExtendShutdownTimerForPostAutoUpdateProcess() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemStateMgrGetCurrentState() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemStateMgrGetTriggerCode() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemStateMgrIsBdDriveReady() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemStateMgrIsGpuPerformanceNormal() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemStateMgrIsShellUIShutdownInProgress() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemStateMgrIsStandbyModeEnabled() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemStateMgrLeaveMediaPlaybackMode() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemStateMgrNotifySystemSuspendResumeProgress() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemStateMgrReboot() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemStateMgrSendCecOneTouchPlayCommand() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemStateMgrStartRebootTimer() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemStateMgrStartShutdownTimer() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemStateMgrStartStadbyTimer() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemStateMgrStartVshAutoUpdateTimer() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemStateMgrTickMusicPlayback() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemStateMgrTickPartyChat() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemStateMgrTurnOff() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemStateMgrVshAutoUpdate() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemStateMgrWaitVshAutoUpdateVerifyDone() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemStateMgrWakeUp() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI Func_89F262179C22B49E() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI Func_AC8A8FAB4A1696B8() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemServiceInvokeAppLaunchLink() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemServiceShowClosedCaptionAdvancedSettings() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemServiceShowClosedCaptionSettings() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemServiceSetPowerSaveLevel() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemServiceInitializeForShellCore() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI Func_7C1183FC73629929() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemServiceDisablePartyVoice() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemServiceReenablePartyVoice() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemServiceGetPlatformPrivacyDefinitionData() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemServiceGetPlatformPrivacyDefinitionVersion() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemServiceGetPlatformPrivacySetting() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemServiceDeclareReadyForSuspend() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemServiceDisableSuspendNotification() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemServiceEnableSuspendNotification() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemServiceRequestPowerOff() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemServiceRequestReboot() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemServiceAddLocalProcessForPs2Emu() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemServiceGetParentSocketForPs2Emu() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemServiceKillLocalProcessForPs2Emu() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemServiceShowImposeMenuForPs2Emu() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemServiceSaveVideoToken() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemServiceLaunchStore() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemServiceTelemetrySetData() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI Func_C67FC780F5B6F71E() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemServiceLaunchUdsApp() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemServiceLoadExecVideoServiceWebApp() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemServiceDisableVoiceRecognition() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemServiceReenableVoiceRecognition() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemServiceDisableYouTubeAccountLinkNotification() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemServiceEnableYouTubeAccountLinkNotification() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

void PushSystemServiceEvent(const OrbisSystemServiceEvent& event) {
    std::lock_guard<std::mutex> lock(g_event_queue_mutex);
    g_event_queue.push(event);
}

void RegisterLib(HleModuleDefinition& module) {
    g_sdk_version = Core::GetGuestCompiledSdkVersion();

    auto& lib_appmessaging = module.AddLibrary("libSceAppMessaging", 1, "libSceSystemService");
    lib_appmessaging.Export<&sceAppMessagingClearEventFlag>("alZfRdr2RP8");
    lib_appmessaging.Export<&sceAppMessagingReceiveMsg>("jKgAUl6cLy0");
    lib_appmessaging.Export<&sceAppMessagingSendMsg>("+zuv20FsXrA");
    lib_appmessaging.Export<&sceAppMessagingSendMsgToShellCore>("HIwEvx4kf6o");
    lib_appmessaging.Export<&sceAppMessagingSendMsgToShellUI>("5ygy1IPUh5c");
    lib_appmessaging.Export<&sceAppMessagingSetEventFlag>("hdoMbMFIDdE");
    lib_appmessaging.Export<&sceAppMessagingTryGetEventFlag>("iKNXKsUtOjY");
    lib_appmessaging.Export<&sceAppMessagingTryReceiveMsg>("ZVRXXqj1n80");
    lib_appmessaging.Export<&Func_C8E899ABEF7F64C4>("yOiZq+9-ZMQ");
    lib_appmessaging.Export<&Func_F74BA759B9C8D2A1>("90unWbnI0qE");

    auto& lib_lncutil = module.AddLibrary("libSceLncUtil", 1, "libSceSystemService");
    lib_lncutil.Export<&sceLncUtilAcquireCpuBudgetOfExtraAudioDevices>("V350H0h35IU");
    lib_lncutil.Export<&sceLncUtilAcquireCpuBudgetOfImeForBigApp>("GmKMHwvxLlo");
    lib_lncutil.Export<&sceLncUtilAcquireCpuBudgetOfInGameStore>("mC3BKJFlbNI");
    lib_lncutil.Export<&sceLncUtilActivateCdlg>("4dWfNKOT1sg");
    lib_lncutil.Export<&sceLncUtilAddLocalProcess>("j72lst7BFuc");
    lib_lncutil.Export<&sceLncUtilBlockAppSuspend>("u1JVDP28ycg");
    lib_lncutil.Export<&sceLncUtilBlockingGetEventForDaemon>("MxXZ-poqGNs");
    lib_lncutil.Export<&sceLncUtilContinueApp>("93MnzhkAAgk");
    lib_lncutil.Export<&sceLncUtilCrashSyscore>("uaqZvga3Fkg");
    lib_lncutil.Export<&sceLncUtilDeactivateCdlg>("4oofFQudfx0");
    lib_lncutil.Export<&sceLncUtilDeclareReadyForSuspend>("GHUqRrCB2hM");
    lib_lncutil.Export<&sceLncUtilDisableSuspendNotification>("GkcNZBoiDcs");
    lib_lncutil.Export<&sceLncUtilEnableSuspendNotification>("AGnsy1zV34o");
    lib_lncutil.Export<&sceLncUtilFinishSpecialResume>("UukL0EXLQls");
    lib_lncutil.Export<&sceLncUtilForceKillApp>("vquYrvImjPg");
    lib_lncutil.Export<&sceLncUtilForceKillLocalProcess>("NS-XWAN9uoc");
    lib_lncutil.Export<&sceLncUtilGetApp0DirPath>("i-esdF3Kz-g");
    lib_lncutil.Export<&sceLncUtilGetAppCategory>("vbMEQcz6O8g");
    lib_lncutil.Export<&sceLncUtilGetAppFocusedAppStatus>("i+1kluDITlQ");
    lib_lncutil.Export<&sceLncUtilGetAppId>("MVF+elex8Sw");
    lib_lncutil.Export<&sceLncUtilGetAppIdOfBigApp>("Wu+zDz8VIFk");
    lib_lncutil.Export<&sceLncUtilGetAppIdOfMiniApp>("ppWFdoDMMSs");
    lib_lncutil.Export<&sceLncUtilGetAppLaunchedUser>("oYQC9Quj6No");
    lib_lncutil.Export<&sceLncUtilGetAppStatus>("DxRki7T2E44");
    lib_lncutil.Export<&sceLncUtilGetAppStatusListForShellUIReboot>("cyO5ShJxdnE");
    lib_lncutil.Export<&sceLncUtilGetAppTitleId>("g0wTG9KImzI");
    lib_lncutil.Export<&sceLncUtilGetAppType>("1AQf7o8gpHc");
    lib_lncutil.Export<&sceLncUtilGetCdlgExec>("7yXjWLWJFHU");
    lib_lncutil.Export<&sceLncUtilGetCoredumpState>("CgVdl9Sp1G0");
    lib_lncutil.Export<&sceLncUtilGetDbgExecutablePath>("deCYc7iaC5Q");
    lib_lncutil.Export<&sceLncUtilGetEventForDaemon>("yUh0BIPbhVo");
    lib_lncutil.Export<&sceLncUtilGetEventForShellUI>("ZucoOmNsb7w");
    lib_lncutil.Export<&sceLncUtilGetGpuCrashFullDumpAppStatus>("ojmvNKQZNUw");
    lib_lncutil.Export<&sceLncUtilGetLocalProcessStatusList>("wGobSSrBM4s");
    lib_lncutil.Export<&sceLncUtilGetParentSocket>("HRXjUojlG70");
    lib_lncutil.Export<&sceLncUtilGetResultKillApp>("kOd75qDlxBM");
    lib_lncutil.Export<&sceLncUtilGetResultLaunchAppByTitleId>("LZs6hfPMnso");
    lib_lncutil.Export<&sceLncUtilInitialize>("f-Q8Nd33FBc");
    lib_lncutil.Export<&sceLncUtilIsActiveCdlg>("PyNH7p4LVw8");
    lib_lncutil.Export<&sceLncUtilIsAppLaunched>("IGrJsPNL6n4");
    lib_lncutil.Export<&sceLncUtilIsAppSuspended>("teGoPWnEgd4");
    lib_lncutil.Export<&sceLncUtilIsCpuBudgetOfExtraAudioDevicesAvailable>("iUsONHVCDbQ");
    lib_lncutil.Export<&sceLncUtilIsPs2Emu>("i4tm7MB0ZK0");
    lib_lncutil.Export<&sceLncUtilIsShellUiFgAndGameBgCpuMode>("Ry4u8KxkVY4");
    lib_lncutil.Export<&sceLncUtilKickCoredumpOnlyProcMem>("gNn+EZtm1i0");
    lib_lncutil.Export<&sceLncUtilKillApp>("SZ2uH5Abws8");
    lib_lncutil.Export<&sceLncUtilKillAppWithReason>("RBlEzB--JeA");
    lib_lncutil.Export<&sceLncUtilKillLocalProcess>("IhlLdSAX+Jk");
    lib_lncutil.Export<&sceLncUtilLaunchApp>("+nRJUD-7qCk");
    lib_lncutil.Export<&sceLncUtilLoadExec>("wwpRNgW81Cs");
    lib_lncutil.Export<&sceLncUtilNotifyCoredumpRequestEnd>("+8LJld9LIt4");
    lib_lncutil.Export<&sceLncUtilNotifyCoredumpRequestProgress>("HKZmLmGfkd4");
    lib_lncutil.Export<&sceLncUtilNotifyVshReady>("-3moAnxKYkc");
    lib_lncutil.Export<&sceLncUtilRaiseException>("P563r-eGAh4");
    lib_lncutil.Export<&sceLncUtilRaiseExceptionLocalProcess>("CJ45DLRQOD8");
    lib_lncutil.Export<&sceLncUtilRegisterCdlgSharedMemoryName>("Qn5JIRI6ZNU");
    lib_lncutil.Export<&sceLncUtilRegisterDaemon>("V25-9U+YauY");
    lib_lncutil.Export<&sceLncUtilRegisterShellUI>("awS+eYVuXJA");
    lib_lncutil.Export<&sceLncUtilReleaseCpuBudgetOfExtraAudioDevices>("QvUYLdPhylQ");
    lib_lncutil.Export<&sceLncUtilReleaseCpuBudgetOfImeForBigApp>("1PQhPdyNCj8");
    lib_lncutil.Export<&sceLncUtilReleaseCpuBudgetOfInGameStore>("QsLhZ+8WvSM");
    lib_lncutil.Export<&sceLncUtilResumeApp>("lD-k3hDhlqA");
    lib_lncutil.Export<&sceLncUtilResumeLocalProcess>("XaC9s-Nr2u4");
    lib_lncutil.Export<&sceLncUtilSetAppFocus>("v7DYuX0G5TQ");

    lib_lncutil.Export<&sceLncUtilSetCdlgExec>("3mHuKF7fsd8");
    lib_lncutil.Export<&sceLncUtilSetControllerFocus>("X8gYbyLG1wk");
    lib_lncutil.Export<&sceLncUtilSetControllerFocusPermission>("NJYAQeP3z7c");
    lib_lncutil.Export<&sceLncUtilStartKillApp>("3+64z-ckBS8");
    lib_lncutil.Export<&sceLncUtilStartLaunchAppByTitleId>("r07vD4SP2sc");
    lib_lncutil.Export<&sceLncUtilSuspendApp>("Y8onQYjuvOU");
    lib_lncutil.Export<&sceLncUtilSuspendBackgroundApp>("8vYXkdXmh-Q");
    lib_lncutil.Export<&sceLncUtilSuspendLocalProcess>("rd+-SzL202E");
    lib_lncutil.Export<&sceLncUtilSystemSuspend>("Kt1k5aBzrcE");
    lib_lncutil.Export<&sceLncUtilTerminate>("cCod+B3EdhI");
    lib_lncutil.Export<&sceLncUtilTryBlockAppSuspend>("msW-hp1U0zo");
    lib_lncutil.Export<&sceLncUtilUnblockAppSuspend>("iRZduYIV1hs");
    lib_lncutil.Export<&sceLncUtilUnregisterCdlgSharedMemoryName>("aVRNp1nOOKY");
    lib_lncutil.Export<&sceLncUtilUnregisterDaemon>("BnMaW5wfnlQ");
    lib_lncutil.Export<&sceLncUtilUnregisterShellUI>("cqui4JUJtbY");

    auto& lib_activatehevcsoft =
        module.AddLibrary("libSceSystemServiceActivateHevcSoft", 1, "libSceSystemService");
    lib_activatehevcsoft.Export<&sceSystemServiceActivateHevcSoft>("f-WtMqIKo20");
    lib_activatehevcsoft.Export<&sceSystemServiceActivateHevcSoftAbort>("s6ucQ90BW3g");
    lib_activatehevcsoft.Export<&sceSystemServiceActivateHevcSoftGetStatus>("MyDvxh8+ckI");
    lib_activatehevcsoft.Export<&sceSystemServiceActivateHevcSoftInit>("ytMU6x1nlmU");
    lib_activatehevcsoft.Export<&sceSystemServiceActivateHevcSoftIsActivated>("djVe06YjzkI");
    lib_activatehevcsoft.Export<&sceSystemServiceActivateHevcSoftStart>("PNO2xlDVdzg");
    lib_activatehevcsoft.Export<&sceSystemServiceActivateHevcSoftTerm>("P-awBIrXrTQ");

    auto& lib_shellcoreutil = module.AddLibrary("libSceShellCoreUtil", 1, "libSceSystemService");
    lib_shellcoreutil.Export<&sceShellCoreUtilAccessibilityZoomLock>("5SfMtsW8h7A");
    lib_shellcoreutil.Export<&sceShellCoreUtilAccessibilityZoomUnlock>("Uku2JpZmoqc");
    lib_shellcoreutil.Export<&sceShellCoreUtilAcquireBgmCpuBudget>("qVBNhnqUz-4");
    lib_shellcoreutil.Export<&sceShellCoreUtilAcquireRemotePlayCpuBudget>("TfVHoRVX2HM");
    lib_shellcoreutil.Export<&sceShellCoreUtilAcquireSharePlayCpuBudget>("fBuukeGZ2FE");
    lib_shellcoreutil.Export<&sceShellCoreUtilActivateAbort>("mpkohyVqCRM");
    lib_shellcoreutil.Export<&sceShellCoreUtilActivateGetStatus>("fkcM5YcqjV8");
    lib_shellcoreutil.Export<&sceShellCoreUtilActivateInit>("x5hqKRKziYU");
    lib_shellcoreutil.Export<&sceShellCoreUtilActivateIsActivated>("jktCMQNgyFc");
    lib_shellcoreutil.Export<&sceShellCoreUtilActivateRecordActivation>("xIMClZZz50k");
    lib_shellcoreutil.Export<&sceShellCoreUtilActivateStart>("MRVnLsn-GRI");
    lib_shellcoreutil.Export<&sceShellCoreUtilActivateStartAsync>("CZrOHqt6oCY");
    lib_shellcoreutil.Export<&sceShellCoreUtilActivateTerm>("ibXh+Mc4wbs");
    lib_shellcoreutil.Export<&sceShellCoreUtilChangeRunLevel>("wtNEh1E9ALA");
    lib_shellcoreutil.Export<&sceShellCoreUtilChangeToStaffModeForIDU>("v81dfnaMfUY");
    lib_shellcoreutil.Export<&sceShellCoreUtilCheckerAbort>("9VDzY7m1NN8");
    lib_shellcoreutil.Export<&sceShellCoreUtilCleanupCrashReport>("AgYSGAQGtXs");
    lib_shellcoreutil.Export<&sceShellCoreUtilClearAppData>("l5bdg4tUTGc");
    lib_shellcoreutil.Export<&sceShellCoreUtilClearPsnAccountInfo>("RnY2HTwqz3A");
    lib_shellcoreutil.Export<&sceShellCoreUtilCrashReportRequestCancel>("SYSL4KtzcAU");
    lib_shellcoreutil.Export<&sceShellCoreUtilDeclareBeginOfExternalStorageAppMove>("KTCPKqvFTok");
    lib_shellcoreutil.Export<&sceShellCoreUtilDeclareEndOfExternalStorageAppMove>("F20xA1NsG9s");
    lib_shellcoreutil.Export<&sceShellCoreUtilDeleteDiscInstalledTitleWorkaroundFile>(
        "XlcBqhyaJyI");
    lib_shellcoreutil.Export<&sceShellCoreUtilDeleteDownloadedHidConfigFile>("yO7OIU45UnQ");
    lib_shellcoreutil.Export<&sceShellCoreUtilDeleteDownloadedNetEvConfigFile>("4SgLbJPUxNw");
    lib_shellcoreutil.Export<&sceShellCoreUtilDeleteDownloadedTitleWorkaroundFile>("ctTYL9lomv8");
    lib_shellcoreutil.Export<&sceShellCoreUtilDeleteSmrHddDummyData>("gYXxtLzFU8Y");
    lib_shellcoreutil.Export<&sceShellCoreUtilDoFsck>("0QN4BUnzF14");
    lib_shellcoreutil.Export<&sceShellCoreUtilDownloadHidConfigFileFromServer>("WN1v3xYoGDw");
    lib_shellcoreutil.Export<&sceShellCoreUtilDownloadNetEvConfigFileFromServer>("A3wbbLmrQV4");
    lib_shellcoreutil.Export<&sceShellCoreUtilDownloadTitleWorkaroundFileFromServer>("5YNnX5Pfquo");
    lib_shellcoreutil.Export<&sceShellCoreUtilEnterPowerLockSection>("9plZCCRm9x4");
    lib_shellcoreutil.Export<&sceShellCoreUtilExecuteCrashReport>("SOmyRqRpKIM");
    lib_shellcoreutil.Export<&sceShellCoreUtilExfatFormatExternalHdd>("+jVaKSG0nHk");
    lib_shellcoreutil.Export<&sceShellCoreUtilExitMiniApp>("0g6-uh4JTP8");
    lib_shellcoreutil.Export<&sceShellCoreUtilExitMiniAppWithValue>("dtx5tcGFVII");
    lib_shellcoreutil.Export<&sceShellCoreUtilFillUpSpaceOnSmrHdd>("F-g-G0oJegs");
    lib_shellcoreutil.Export<&sceShellCoreUtilFormatExternalHdd>("UG9I-iHI-ME");
    lib_shellcoreutil.Export<&sceShellCoreUtilFormatHddForRestore>("LlFmfrkpjW0");
    lib_shellcoreutil.Export<&sceShellCoreUtilFreeUpSpaceOnSmrHdd>("FmjFl9Nvwcw");
    lib_shellcoreutil.Export<&sceShellCoreUtilGetAppData>("WISL-JH-6Ic");
    lib_shellcoreutil.Export<&sceShellCoreUtilGetAppEnableTTS>("XGxXS135WR8");
    lib_shellcoreutil.Export<&sceShellCoreUtilGetAppEnterButtonAssign>("V9b3HfN19vM");
    lib_shellcoreutil.Export<&sceShellCoreUtilGetAppLaunchedParamInt>("u474-bA7ul0");
    lib_shellcoreutil.Export<&sceShellCoreUtilGetAppLaunchedParamIntByBudgetType>("kyFOaxSaP0A");
    lib_shellcoreutil.Export<&sceShellCoreUtilGetAppLaunchedParamString>("f5Z7FIeoHdw");
    lib_shellcoreutil.Export<&sceShellCoreUtilGetAppLaunchedParamStringByBudgetType>("dZ3RfDzgmCY");
    lib_shellcoreutil.Export<&sceShellCoreUtilGetAppLaunchTypeInfo>("ZIKGk+35UDU");
    lib_shellcoreutil.Export<&sceShellCoreUtilGetAutoPowerDownRemainingSeconds>("5gIVIzipgsw");
    lib_shellcoreutil.Export<&sceShellCoreUtilGetBasicProductShape>("lAvSrKAjxCA");
    lib_shellcoreutil.Export<&sceShellCoreUtilGetCheckerString>("EwfSRaPlCE4");
    lib_shellcoreutil.Export<&sceShellCoreUtilGetCheckerStringEx>("gAyT42nwElM");
    lib_shellcoreutil.Export<&sceShellCoreUtilGetCloudClientStatus>("Mg3P1Z4Xavs");
    lib_shellcoreutil.Export<&sceShellCoreUtilGetCrashReportCoreFileSetSize>("FcAheKO8u7c");
    lib_shellcoreutil.Export<&sceShellCoreUtilGetCrashReportFilterInfoStart>("jCJ+gks483A");
    lib_shellcoreutil.Export<&sceShellCoreUtilGetCrashReportInfoForBoot>("-ROAAenn4Xg");
    lib_shellcoreutil.Export<&sceShellCoreUtilGetCrashReportInfoForBootStart>("V9LadIvu5Ko");
    lib_shellcoreutil.Export<&sceShellCoreUtilGetCrashReportInfoStart>("J5OPALFNdFE");
    lib_shellcoreutil.Export<&sceShellCoreutilGetCrashReportProcessInformation>("368es-zmQuc");
    lib_shellcoreutil.Export<&sceShellCoreUtilGetCrashReportResult>("NTttBlD2Xbk");
    lib_shellcoreutil.Export<&sceShellCoreUtilGetCrashReportStatus>("4YQ-w9Xwn7s");
    lib_shellcoreutil.Export<&sceShellCoreUtilGetCrashReportUploadStatus>("L6R0jU7yTTQ");
    lib_shellcoreutil.Export<&sceShellCoreUtilGetDeviceIndexBehavior>("oINHTqU1qvY");
    lib_shellcoreutil.Export<&sceShellCoreUtilGetDeviceIndexBehaviorWithTimeout>("vPxKoc5MyxQ");

    lib_shellcoreutil.Export<&sceShellCoreUtilGetEffectiveTotalSizeOfUserPartition>("rkV5b-p490g");
    lib_shellcoreutil.Export<&sceShellCoreUtilGetFreeSizeOfAvContentsTmp>("guf+xcMoCas");
    lib_shellcoreutil.Export<&sceShellCoreUtilGetFreeSizeOfUserPartition>("ZbY5LxmH6uA");
    lib_shellcoreutil.Export<&sceShellCoreUtilGetFsckProgress>("1qbUFXlBXFw");
    lib_shellcoreutil.Export<&sceShellCoreUtilGetGameLiveStreamingStatus>("-g0pBZ2JdAc");
    lib_shellcoreutil.Export<&sceShellCoreUtilGetGnmCompositorOnScreenProfilerFlag>("g8T4x0GD9Wo");
    lib_shellcoreutil.Export<&sceShellCoreUtilGetGpuLoadEmulationMode>("beQ90Sx6c8g");
    lib_shellcoreutil.Export<&sceShellCoreUtilGetGpuLoadEmulationModeByAppId>("ns8HVzVqaNo");
    lib_shellcoreutil.Export<&sceShellCoreUtilGetHidConfigFileInfoString>("kn3vBOTg-ok");
    lib_shellcoreutil.Export<&sceShellCoreUtilGetHidConfigFileString>("97L0D3+iBDE");
    lib_shellcoreutil.Export<&sceShellCoreUtilGetHidConfigName>("NZWLG-imDlU");
    lib_shellcoreutil.Export<&sceShellCoreUtilGetHidConfigNum>("RM1Xb5Hcq4w");
    lib_shellcoreutil.Export<&sceShellCoreUtilGetIDUMode>("93trbeNjx7c");
    lib_shellcoreutil.Export<&sceShellCoreUtilGetImposeMenuFlagForPs2Emu>("Ac3I81u9ky4");
    lib_shellcoreutil.Export<&sceShellCoreUtilGetManifestFileStatus>("39lewWn5+G0");
    lib_shellcoreutil.Export<&sceShellCoreUtilGetNeedSizeOfAppContent>("kuErIHXWIpc");
    lib_shellcoreutil.Export<&sceShellCoreUtilGetNetEvConfigFileInfoString>("wFvgq-KXT0Q");
    lib_shellcoreutil.Export<&sceShellCoreUtilGetOptimizationStatus>("m5OsHQx9Ni4");
    lib_shellcoreutil.Export<&sceShellCoreUtilGetOutOfVrPlayZoneWarning>("qEUJBsB7yMk");
    lib_shellcoreutil.Export<&sceShellCoreUtilGetPapcGamePcl>("lgbdvT36kTE");
    lib_shellcoreutil.Export<&sceShellCoreUtilGetPbtcUserInfoList>("bTmtBchzFps");
    lib_shellcoreutil.Export<&sceShellCoreUtilGetPlatformPrivacyDefinitionEventData>("lXlP+jhO8QI");
    lib_shellcoreutil.Export<&sceShellCoreUtilGetPlatformPrivacySetting>("CKTyfq2tb7k");
    lib_shellcoreutil.Export<&sceShellCoreUtilGetProgressOfFormatExternalHdd>("VxWJ7DUrEIQ");
    lib_shellcoreutil.Export<&sceShellCoreUtilGetProgressOfFsck>("3M1tCF9VfoE");
    lib_shellcoreutil.Export<&sceShellCoreUtilGetPsnAccountInfo>("x6STXhIEG0M");
    lib_shellcoreutil.Export<&sceShellCoreUtilGetPsStoreIconLayout>("1G3xnMBZpYI");
    lib_shellcoreutil.Export<&sceShellCoreUtilGetPsStoreIconState>("zS6ZPLgQJcA");
    lib_shellcoreutil.Export<&sceShellCoreUtilGetRegion>("9coQ7gTfwhA");
    lib_shellcoreutil.Export<&sceShellCoreUtilGetRemotePlayStatus>("ai7LcBcf6Rs");
    lib_shellcoreutil.Export<&sceShellCoreUtilGetRunLevel>("HeZzL2xbRJY");
    lib_shellcoreutil.Export<&sceShellCoreUtilGetSharePlayStatus>("L5mESo+Iq+k");
    lib_shellcoreutil.Export<&sceShellCoreUtilGetShellUIVMStats>("hQClZK9mdkk");
    lib_shellcoreutil.Export<&sceShellCoreUtilGetSmrHddInfoString>("fRurGDbUulc");
    lib_shellcoreutil.Export<&sceShellCoreUtilGetSocialScreenStatus>("nG+HNBwQ4sw");
    lib_shellcoreutil.Export<&sceShellCoreUtilGetSplashScreenState>("WH6O4hriE-0");
    lib_shellcoreutil.Export<&sceShellCoreUtilGetSupportSiteURL>("PPQxiE4lbyY");
    lib_shellcoreutil.Export<&sceShellCoreUtilGetSuspendConfirmationDialogFlag>("9i+R1rj6Trk");
    lib_shellcoreutil.Export<&sceShellCoreUtilGetSystemBGState>("WKxOVIkISxA");
    lib_shellcoreutil.Export<&sceShellCoreUtilGetSystemBGWaveColor>("W5HtGRCZ1iE");
    lib_shellcoreutil.Export<&sceShellCoreUtilGetSystemBGWaveState>("D-6S9JHI6A0");
    lib_shellcoreutil.Export<&sceShellCoreUtilGetTitleWorkaroundFileInfoString>("ZGbkd2hWhJU");
    lib_shellcoreutil.Export<&sceShellCoreUtilGetTitleWorkaroundFileString>("vq8ubGb2XjQ");
    lib_shellcoreutil.Export<&sceShellCoreUtilGetUIStatus>("fORZmlh1TQo");
    lib_shellcoreutil.Export<&sceShellCoreUtilGetUserFocus>("E4I7uCoWbkM");
    lib_shellcoreutil.Export<&sceShellCoreUtilGetUserIdOfMorpheusUser>("plK52OfeEIc");
    lib_shellcoreutil.Export<&sceShellCoreUtilGetVersionNumberOfCameraCalibrationData>(
        "VbEHW7RrJ+w");
    lib_shellcoreutil.Export<&sceShellCoreUtilGoBackToKratosCurrentSessionGame>("0y01ndm0BA8");
    lib_shellcoreutil.Export<&sceShellCoreUtilHideBlocksFromUser>("oh68H-4hEAE");
    lib_shellcoreutil.Export<&sceShellCoreUtilIncrementVersionNumberOfCameraCalibrationData>(
        "DviyPC-JJ1k");
    lib_shellcoreutil.Export<&sceShellCoreUtilIsAccessibilityZoomLocked>("2b-b5AouLv4");
    lib_shellcoreutil.Export<&sceShellCoreUtilIsBgmCpuBudgetAcquired>("soq7GTbVMkw");
    lib_shellcoreutil.Export<&sceShellCoreUtilIsBgmCpuBudgetAvailable>("vYHJtZyhhEI");
    lib_shellcoreutil.Export<&sceShellCoreUtilIsBgmPlaying>("-Lpr5gHkHkc");
    lib_shellcoreutil.Export<&sceShellCoreUtilIsExternalStorageAppMoveInProgress>("mpeGML7ulA8");
    lib_shellcoreutil.Export<&sceShellCoreUtilIsEyeToEyeDistanceAdjusted>("PGsAGnnRstY");
    lib_shellcoreutil.Export<&sceShellCoreUtilIsGameLiveStreamingOnAir>("KyQY2KfMxKw");
    lib_shellcoreutil.Export<&sceShellCoreUtilIsImposeScreenOverlaid>("izo3BrmWZDM");
    lib_shellcoreutil.Export<&sceShellCoreUtilIsInSystemSuspendBlackList>("wCbG33VsbqQ");
    lib_shellcoreutil.Export<&sceShellCoreUtilIsInternalKratosUser>("mTZxVC3pebc");
    lib_shellcoreutil.Export<&sceShellCoreUtilIsKilledOrSuspendedByLogout>("44PCVgTBBCw");
    lib_shellcoreutil.Export<&sceShellCoreUtilIsNeededCrashReport>("KH0InA0uStg");
    lib_shellcoreutil.Export<&sceShellCoreUtilIsPowerSaveAlertRequested>("3JNHzrEDnrk");
    lib_shellcoreutil.Export<&sceShellCoreUtilIsRemotePlayCpuBudgetAcquired>("CWcxjT6X+1c");

    lib_shellcoreutil.Export<&sceShellCoreUtilIsScreenSaverOn>("WIEUJ61AwvU");
    lib_shellcoreutil.Export<&sceShellCoreUtilIsSharePlayCpuBudgetAcquired>("gWMlFq4N9Lw");
    lib_shellcoreutil.Export<&sceShellCoreUtilIsShowCrashReport>("GEZ9sIz3wuM");
    lib_shellcoreutil.Export<&sceShellCoreUtilIsTemperatureDanger>("vzWoetyaUuA");
    lib_shellcoreutil.Export<&sceShellCoreUtilIsTitleWorkaroundEnabled>("4dsNPwVODKM");
    lib_shellcoreutil.Export<&sceShellCoreUtilIsUsbMassStorageMounted>("IHHSdVBTwBc");
    lib_shellcoreutil.Export<&sceShellCoreUtilLaunchByUri>("GYUk4t27Myw");
    lib_shellcoreutil.Export<&sceShellCoreUtilLeavePowerLockSection>("nENvUAsAKdY");
    lib_shellcoreutil.Export<&sceShellCoreUtilLog>("2rOYe6lVCVQ");
    lib_shellcoreutil.Export<&sceShellCoreUtilMakeManifestFile>("-Sp1aaqI1SQ");
    lib_shellcoreutil.Export<&sceShellCoreUtilMountAppRight>("aCkM+OaGv3g");
    lib_shellcoreutil.Export<&sceShellCoreUtilMountDownloadDataForShellUI>("juqlPZWkJGc");
    lib_shellcoreutil.Export<&sceShellCoreUtilMountHddForBackup>("qNe8uNe3EpQ");
    lib_shellcoreutil.Export<&sceShellCoreUtilMountHddForRestore>("bRCLw49N4hE");
    lib_shellcoreutil.Export<&sceShellCoreUtilNavigateToAnotherApp>("1e7CmFlJveU");
    lib_shellcoreutil.Export<&sceShellCoreUtilNavigateToGoHome>("n9xRQPtUP0g");
    lib_shellcoreutil.Export<&sceShellCoreUtilNavigateToLaunchedApp>("Mi9-CweviUo");
    lib_shellcoreutil.Export<&sceShellCoreUtilNotificationCancelForIDU>("V-5cjs+9kI0");
    lib_shellcoreutil.Export<&sceShellCoreUtilNotificationRequestedForIDU>("VQRWOxYGays");
    lib_shellcoreutil.Export<&sceShellCoreUtilNotifyBgmCoreTermination>("roUQwCYYegE");
    lib_shellcoreutil.Export<&sceShellCoreUtilNotifyFarsightUIDone>("4CzZUVleMcE");
    lib_shellcoreutil.Export<&sceShellCoreUtilNotifyFsReadError>("awBTm0vNaos");
    lib_shellcoreutil.Export<&sceShellCoreUtilNotifyPsnAccountInfoReceived>("dk-PIxWMp8k");
    lib_shellcoreutil.Export<&sceShellCoreUtilNotifyYouTubeAccountLinkStatusChanged>("IldAc7Eq5-c");
    lib_shellcoreutil.Export<&sceShellCoreUtilPfAuthClientConsoleTokenClearCache>("Tgs5zOUfQSc");
    lib_shellcoreutil.Export<&sceShellCoreUtilPostActivityForPsNow>("pb2XPMV5beI");
    lib_shellcoreutil.Export<&sceShellCoreUtilPostErrorLog>("-hrMXdpZuDU");
    lib_shellcoreutil.Export<&sceShellCoreUtilPostLaunchConfirmResult>("fCeSFo0IM-w");
    lib_shellcoreutil.Export<&sceShellCoreUtilPostPsmEventToShellUI>("cZCJTMamDOE");
    lib_shellcoreutil.Export<&sceShellCoreUtilPreNotifyOfGameLiveStreaming>("PGHjjtZxKvs");
    lib_shellcoreutil.Export<&sceShellCoreUtilPreNotifyOfRemotePlay>("K-QFvDXYSbg");
    lib_shellcoreutil.Export<&sceShellCoreUtilPreNotifyOfSharePlay>("HBA-tCWUXP8");
    lib_shellcoreutil.Export<&sceShellCoreUtilReleaseBgmCpuBudget>("EFhM9SF2aSQ");
    lib_shellcoreutil.Export<&sceShellCoreUtilReleaseRemotePlayCpuBudget>("cfJZThTSxQ0");
    lib_shellcoreutil.Export<&sceShellCoreUtilReleaseSharePlayCpuBudget>("jKnwOdgck5g");
    lib_shellcoreutil.Export<&sceShellCoreUtilReportSessionErrorToGaikaiController>("yO-ekZ5toaQ");
    lib_shellcoreutil.Export<&sceShellCoreUtilReportUnexpectedFatalErrorToSystemTelemetry>(
        "lF96Sr8Jf0s");
    lib_shellcoreutil.Export<&sceShellCoreUtilRequestCameraCalibration>("-yYPJb0ejO8");
    lib_shellcoreutil.Export<&sceShellCoreUtilRequestEjectDevice>("8+CmlQdq7u8");
    lib_shellcoreutil.Export<&sceShellCoreUtilRequestRebootApp>("+2paAsKqXOQ");
    lib_shellcoreutil.Export<&sceShellCoreUtilRequestShutdown>("7JgSJnaByIs");
    lib_shellcoreutil.Export<&sceShellCoreUtilResetAutoPowerDownTimer>("IzQN+F5q3wg");
    lib_shellcoreutil.Export<&sceShellCoreUtilResetBgdcConfig>("7yUQmZWoqVg");
    lib_shellcoreutil.Export<&sceShellCoreUtilSetAppData>("xKSgaSVX1io");
    lib_shellcoreutil.Export<&sceShellCoreUtilSetBgmProhibition>("dS1+1D1LRHs");
    lib_shellcoreutil.Export<&sceShellCoreUtilSetDeviceIndexBehavior>("l96YlUEtMPk");
    lib_shellcoreutil.Export<&sceShellCoreUtilSetGameLiveStreamingOnAirFlag>("bC8vo608P2E");
    lib_shellcoreutil.Export<&sceShellCoreUtilSetGameLiveStreamingStatus>("K33+EwitWlo");
    lib_shellcoreutil.Export<&sceShellCoreUtilSetGnmCompositorOnScreenProfilerFlag>("m65uKv7IAkI");
    lib_shellcoreutil.Export<&sceShellCoreUtilSetGpuLoadEmulationMode>("MeboioVomns");
    lib_shellcoreutil.Export<&sceShellCoreUtilSetGpuLoadEmulationModeByAppId>("zd4oVXWGD2Y");
    lib_shellcoreutil.Export<&sceShellCoreUtilSetIDUMode>("4Pd0g-lGEM0");
    lib_shellcoreutil.Export<&sceShellCoreUtilSetImposeStatusFlag>("TJp3kdSGsIw");
    lib_shellcoreutil.Export<&sceShellCoreUtilSetPsStoreIconLayout>("qtjjorW1V94");
    lib_shellcoreutil.Export<&sceShellCoreUtilSetPsStoreIconState>("g787tMBA1TE");
    lib_shellcoreutil.Export<&sceShellCoreUtilSetRemotePlayStatus>("jqj5vbglbZU");
    lib_shellcoreutil.Export<&sceShellCoreUtilSetSharePlayStatus>("l22TAIbbtFw");
    lib_shellcoreutil.Export<&sceShellCoreUtilSetSkipUpdateCheck>("IWSCO20RwIY");
    lib_shellcoreutil.Export<&sceShellCoreUtilSetSocialScreenStatus>("nA5rRwLrgIU");
    lib_shellcoreutil.Export<&sceShellCoreUtilSetSplashScreenState>("2Pms7iCE-Fo");
    lib_shellcoreutil.Export<&sceShellCoreUtilSetSystemBGState>("kfyuElAEnis");
    lib_shellcoreutil.Export<&sceShellCoreUtilSetSystemBGWaveColor>("Ujz25JX-jPM");
    lib_shellcoreutil.Export<&sceShellCoreUtilSetSystemBGWaveState>("GB19cfR-Tis");
    lib_shellcoreutil.Export<&sceShellCoreUtilSetUIStatus>("atiUTsTFJ3k");

    lib_shellcoreutil.Export<&sceShellCoreUtilSetUserFocus>("-9djWj1NU4E");
    lib_shellcoreutil.Export<&sceShellCoreUtilShowCriticalErrorDialog>("lW+8pdTQMmg");
    lib_shellcoreutil.Export<&sceShellCoreUtilShowErrorDialog>("0ptZiu0jBJs");
    lib_shellcoreutil.Export<&sceShellCoreUtilShowErrorDialogWithFormatArgs>("chZFHnGa9x4");
    lib_shellcoreutil.Export<&sceShellCoreUtilShowErrorDialogWithParam>("yxiUUPJoyYI");
    lib_shellcoreutil.Export<&sceShellCoreUtilShowPsUnderLockIndicator>("GjOxjIVZA1Y");
    lib_shellcoreutil.Export<&sceShellCoreUtilSignalUserInput>("R013D1VIETQ");
    lib_shellcoreutil.Export<&sceShellCoreUtilStartOptimization>("nu542EmGFD4");
    lib_shellcoreutil.Export<&sceShellCoreUtilStartPsNowGame>("HhBo--ix7Lg");
    lib_shellcoreutil.Export<&sceShellCoreUtilStopOptimization>("kozqEeuRwrk");
    lib_shellcoreutil.Export<&sceShellCoreUtilStopPsNowGame>("9dvVBukqOsw");
    lib_shellcoreutil.Export<&sceShellCoreUtilTestBusTransferSpeed>("dbwyzALlKOQ");
    lib_shellcoreutil.Export<&sceShellCoreUtilTickHeartBeat>("DWVv0MlE1sw");
    lib_shellcoreutil.Export<&sceShellCoreUtilTriggerPapcRecalculation>("VxRZE4CZQw8");
    lib_shellcoreutil.Export<&sceShellCoreUtilTriggerPapcUpdate>("CSl1MAdUbYs");
    lib_shellcoreutil.Export<&sceShellCoreUtilTurnOffScreenSaver>("lcp9E77DAB4");
    lib_shellcoreutil.Export<&sceShellCoreUtilUnmountAppRight>("T9xeifEUF3w");
    lib_shellcoreutil.Export<&sceShellCoreUtilUnmountDownloadDataForShellUI>("qqL5VYwFLgo");
    lib_shellcoreutil.Export<&sceShellCoreUtilUnmountHddForBackup>("YvCj4cb1-jU");
    lib_shellcoreutil.Export<&sceShellCoreUtilUnmountHddForRestore>("oeyHRt5PP+Q");
    lib_shellcoreutil.Export<&sceShellCoreUtilWriteSmrHddDummyData>("JTctYix8NXU");
    lib_shellcoreutil.Export<&sceShellCoreUtilNpDebugSpecialNotification>("Hlylpx+n8Cg");
    lib_shellcoreutil.Export<&Func_6D43644F75C38346>("bUNkT3XDg0Y");
    lib_shellcoreutil.Export<&Func_739FB849CB28F445>("c5+4Scso9EU");
    lib_shellcoreutil.Export<&Func_B20628FF35C74111>("sgYo-zXHQRE");

    auto& lib_jvm = module.AddLibrary("libSceSystemService_jvm", 1, "libSceSystemService");
    lib_jvm.Export<&sceSystemServiceAddLocalProcessForJvm>("jPKapVQLX70");
    lib_jvm.Export<&sceSystemServiceGetParentSocketForJvm>("zqjkZ5VKFSg");
    lib_jvm.Export<&sceSystemServiceKillLocalProcessForJvm>("2TJ5KzC73gY");

    auto& lib = module.AddLibrary("libSceSystemService", 1, "libSceSystemService");
    lib.Export<&sceSystemServiceAcquireFb0>("0z7srulNt7U");
    lib.Export<&sceSystemServiceAddLocalProcess>("0cl8SuwosPQ");
    lib.Export<&sceSystemServiceAddLocalProcessForPsmKit>("cltshBrDLC0");
    lib.Export<&sceSystemServiceChangeAcpClock>("FI+VqGdttvI");
    lib.Export<&sceSystemServiceChangeCpuClock>("ec72vt3WEQo");
    lib.Export<&sceSystemServiceChangeGpuClock>("Z5RgV4Chwxg");
    lib.Export<&sceSystemServiceChangeMemoryClock>("LFo00RWzqRU");
    lib.Export<&sceSystemServiceChangeMemoryClockToBaseMode>("MyBXslDE+2o");
    lib.Export<&sceSystemServiceChangeMemoryClockToDefault>("qv+X8gozqF4");
    lib.Export<&sceSystemServiceChangeMemoryClockToMultiMediaMode>("fOsE5pTieqY");
    lib.Export<&sceSystemServiceChangeNumberOfGpuCu>("5MLppFJZyX4");
    lib.Export<&sceSystemServiceChangeSamuClock>("lgTlIAEJ33M");
    lib.Export<&sceSystemServiceChangeUvdClock>("BQUi7AW+2tQ");
    lib.Export<&sceSystemServiceChangeVceClock>("fzguXBQzNvI");
    lib.Export<&sceSystemServiceDisableMusicPlayer>("x1UB9bwDSOw");
    lib.Export<&sceSystemServiceDisablePersonalEyeToEyeDistanceSetting>("Mr1IgQaRff0");
    lib.Export<&sceSystemServiceDisableSuspendConfirmationDialog>("PQ+SjXAg3EM");
    lib.Export<&sceSystemServiceEnablePersonalEyeToEyeDistanceSetting>("O3irWUQ2s-g");
    lib.Export<&sceSystemServiceEnableSuspendConfirmationDialog>("Rn32O5PDlmo");
    lib.Export<&sceSystemServiceGetAppFocusedAppStatus>("xjE7xLfrLUk");
    lib.Export<&sceSystemServiceGetAppIdOfBigApp>("f4oDTxAJCHE");
    lib.Export<&sceSystemServiceGetAppIdOfMiniApp>("BBSmGrxok5o");
    lib.Export<&sceSystemServiceGetAppStatus>("t5ShV0jWEFE");
    lib.Export<&sceSystemServiceGetAppType>("YLbhAXS20C0");
    lib.Export<&sceSystemServiceGetDisplaySafeAreaInfo>("1n37q1Bvc5Y");
    lib.Export<&sceSystemServiceGetEventForDaemon>("JFg3az5ITN4");
    lib.Export<&sceSystemServiceGetGpuLoadEmulationMode>("4imyVMxX5-8");
    lib.Export<&sceSystemServiceGetHdrToneMapLuminance>("mPpPxv5CZt4");
    lib.Export<&sceSystemServiceGetLocalProcessStatusList>("ZNIuJjqdtgI");
    lib.Export<&sceSystemServiceGetParentSocket>("UMIlrOlGNQU");
    lib.Export<&sceSystemServiceGetParentSocketForPsmKit>("4ZYuSI8i2aM");
    lib.Export<&sceSystemServiceGetPSButtonEvent>("gbUBqHCEgAI");
    lib.Export<&sceSystemServiceGetRenderingMode>("jA629PcMCKU");
    lib.Export<&sceSystemServiceGetStatus>("rPo6tV8D9bM");
    lib.Export<&sceSystemServiceGetTitleWorkaroundInfo>("VrvpoJEoSSU");
    lib.Export<&sceSystemServiceGetVersionNumberOfCameraCalibrationData>("s4OcLqLsKn0");
    lib.Export<&sceSystemServiceHideSplashScreen>("Vo5V8KAwCmk");
    lib.Export<&sceSystemServiceIsAppSuspended>("d-15YTCUMVU");
    lib.Export<&sceSystemServiceIsBgmPlaying>("SYqaqLuQU6w");
    lib.Export<&sceSystemServiceIsEyeToEyeDistanceAdjusted>("O4x1B7aXRYE");
    lib.Export<&sceSystemServiceIsScreenSaverOn>("bMDbofWFNfQ");
    lib.Export<&sceSystemServiceIsShellUiFgAndGameBgCpuMode>("KQFyDkgAjVs");
    lib.Export<&sceSystemServiceKillApp>("N4RkyJh7FtA");
    lib.Export<&sceSystemServiceKillLocalProcess>("6jpZY0WUwLM");
    lib.Export<&sceSystemServiceKillLocalProcessForPsmKit>("7cTc7seJLfQ");
    lib.Export<&sceSystemServiceLaunchApp>("l4FB3wNa-Ac");
    lib.Export<&sceSystemServiceLaunchEventDetails>("wX9wVFaegaM");
    lib.Export<&sceSystemServiceLaunchTournamentList>("G5AwzWnHxks");
    lib.Export<&sceSystemServiceLaunchTournamentsTeamProfile>("wIc92b0x6hk");
    lib.Export<&sceSystemServiceLaunchWebBrowser>("-+3hY+y8bNo");
    lib.Export<&sceSystemServiceLoadExec>("JoBqSQt1yyA");
    lib.Export<&sceSystemServiceNavigateToAnotherApp>("9ScDVErRRgw");
    lib.Export<&sceSystemServiceNavigateToGoBack>("e4E3MIEAS2A");
    lib.Export<&sceSystemServiceNavigateToGoBackWithValue>("ZeubLhPDitw");
    lib.Export<&sceSystemServiceNavigateToGoHome>("x2-o9eBw3ZU");
    lib.Export<&sceSystemServiceParamGetInt>("fZo48un7LK4");
    lib.Export<&sceSystemServiceParamGetString>("SsC-m-S9JTA");
    lib.Export<&sceSystemServicePowerTick>("XbbJC3E+L5M");
    lib.Export<&sceSystemServiceRaiseExceptionLocalProcess>("2xenlv7M-UU");
    lib.Export<&sceSystemServiceReceiveEvent>("656LMQSrg6U");
    lib.Export<&sceSystemServiceReenableMusicPlayer>("9kPCz7Or+1Y");
    lib.Export<&sceSystemServiceRegisterDaemon>("Pi3K47Xw0ss");
    lib.Export<&sceSystemServiceReleaseFb0>("Oms065qIClY");
    lib.Export<&sceSystemServiceReportAbnormalTermination>("3s8cHiCBKBE");

    lib.Export<&sceSystemServiceRequestCameraCalibration>("3ZFpzcRqYsk");
    lib.Export<&sceSystemServiceRequestToChangeRenderingMode>("P71fvnHyFTQ");
    lib.Export<&sceSystemServiceResumeLocalProcess>("tMuzuZcUIcA");
    lib.Export<&sceSystemServiceSetControllerFocusPermission>("DNE77sfNw5Y");
    lib.Export<&sceSystemServiceSetGpuLoadEmulationMode>("eLWnPuja+Y8");
    lib.Export<&sceSystemServiceSetOutOfVrPlayAreaFlag>("Xn-eH9-Fu60");
    lib.Export<&sceSystemServiceSetOutOfVrPlayZoneWarning>("sgRPNJjrWjg");
    lib.Export<&sceSystemServiceShowControllerSettings>("w9wlKcHrmm8");
    lib.Export<&sceSystemServiceShowDisplaySafeAreaSettings>("tPfQU2pD4-M");
    lib.Export<&sceSystemServiceShowEyeToEyeDistanceSetting>("f8eZvJ8hV6o");
    lib.Export<&sceSystemServiceSuspendBackgroundApp>("vY1-RZtvvbk");
    lib.Export<&sceSystemServiceSuspendLocalProcess>("kTiAx7e2zU4");
    lib.Export<&sceSystemServiceTickVideoPlayback>("zlXqkzPY-ds");
    lib.Export<&sceSystemServiceTurnOffScreenSaver>("vOhqz-IMiW4");
    lib.Export<&Func_9031A344CB540F1A>("kDGjRMtUDxo");
    lib.Export<&Func_A9D4CF2568EAB837>("qdTPJWjquDc");

    auto& lib_webapp = module.AddLibrary("libSceSystemServiceWebApp", 1, "libSceSystemService");
    lib_webapp.Export<&sceSystemServiceLaunchWebApp>("f34qn7XA3QE");
    lib_webapp.Export<&sceSystemServicePushEventToWebApp>("uElcdmhh-c8");

    auto& lib_dbg = module.AddLibrary("libSceSystemServiceDbg", 1, "libSceSystemService");
    lib_dbg.Export<&sceSystemServiceGetDbgExecutablePath>("0TDfP7R4fiQ");

    auto& lib_activatehevc =
        module.AddLibrary("libSceSystemServiceActivateHevc", 1, "libSceSystemService");
    lib_activatehevc.Export<&sceSystemServiceActivateHevc>("+2uXfrrQCyk");
    lib_activatehevc.Export<&sceSystemServiceActivateHevcAbort>("VXA8STT529w");
    lib_activatehevc.Export<&sceSystemServiceActivateHevcGetStatus>("-9LzYPdangA");
    lib_activatehevc.Export<&sceSystemServiceActivateHevcInit>("BgjPgbXKYjE");
    lib_activatehevc.Export<&sceSystemServiceActivateHevcIsActivated>("2HHfdrT+rnQ");
    lib_activatehevc.Export<&sceSystemServiceActivateHevcStart>("E9FdusyklCA");
    lib_activatehevc.Export<&sceSystemServiceActivateHevcTerm>("tImUgGSSHpc");

    auto& lib_activatempeg2 =
        module.AddLibrary("libSceSystemServiceActivateMpeg2", 1, "libSceSystemService");
    lib_activatempeg2.Export<&sceSystemServiceActivateMpeg2Abort>("F-nn3DvNKww");
    lib_activatempeg2.Export<&sceSystemServiceActivateMpeg2GetStatus>("W-U8F5o2SHg");
    lib_activatempeg2.Export<&sceSystemServiceActivateMpeg2Init>("PkRTWNBI4IQ");
    lib_activatempeg2.Export<&sceSystemServiceActivateMpeg2IsActivated>("aVZb961bWBU");
    lib_activatempeg2.Export<&sceSystemServiceActivateMpeg2Start>("-7zMNJ1Ap1c");
    lib_activatempeg2.Export<&sceSystemServiceActivateMpeg2Term>("JjIspXDbL6o");

    auto& lib_systemstatemgr = module.AddLibrary("libSceSystemStateMgr", 1, "libSceSystemService");
    lib_systemstatemgr.Export<&sceSystemStateMgrCancelShutdownTimer>("eBFzDYThras");
    lib_systemstatemgr.Export<&sceSystemStateMgrEnterMediaPlaybackMode>("Ap5dJ0zHRVY");
    lib_systemstatemgr.Export<&sceSystemStateMgrEnterStandby>("Laac0S4FuhE");
    lib_systemstatemgr.Export<&sceSystemStateMgrExtendShutdownTimer>("rSquvOtwQmk");
    lib_systemstatemgr.Export<&sceSystemStateMgrExtendShutdownTimerForPostAutoUpdateProcess>(
        "FzjISMWw5Xg");
    lib_systemstatemgr.Export<&sceSystemStateMgrGetCurrentState>("ze0ky5Q1yE8");
    lib_systemstatemgr.Export<&sceSystemStateMgrGetTriggerCode>("wlxvESTUplk");
    lib_systemstatemgr.Export<&sceSystemStateMgrIsBdDriveReady>("cmjuYpVujQs");
    lib_systemstatemgr.Export<&sceSystemStateMgrIsGpuPerformanceNormal>("texLPLDXDso");
    lib_systemstatemgr.Export<&sceSystemStateMgrIsShellUIShutdownInProgress>("asLBe0esmIY");
    lib_systemstatemgr.Export<&sceSystemStateMgrIsStandbyModeEnabled>("j3IrOCL+DmM");
    lib_systemstatemgr.Export<&sceSystemStateMgrLeaveMediaPlaybackMode>("88y5DztlXBE");
    lib_systemstatemgr.Export<&sceSystemStateMgrNotifySystemSuspendResumeProgress>("H2f6ZwIqLJg");
    lib_systemstatemgr.Export<&sceSystemStateMgrReboot>("uR1wFHXX1XQ");
    lib_systemstatemgr.Export<&sceSystemStateMgrSendCecOneTouchPlayCommand>("gPx1b36zyMY");
    lib_systemstatemgr.Export<&sceSystemStateMgrStartRebootTimer>("PcJ5DLzZXSs");
    lib_systemstatemgr.Export<&sceSystemStateMgrStartShutdownTimer>("7qf7mhzOQPo");
    lib_systemstatemgr.Export<&sceSystemStateMgrStartStadbyTimer>("ZwhQSHTqGpE");
    lib_systemstatemgr.Export<&sceSystemStateMgrStartVshAutoUpdateTimer>("YWftBq50hcA");
    lib_systemstatemgr.Export<&sceSystemStateMgrTickMusicPlayback>("ypl-BoZZKOM");
    lib_systemstatemgr.Export<&sceSystemStateMgrTickPartyChat>("GvqPsPX4EUI");
    lib_systemstatemgr.Export<&sceSystemStateMgrTurnOff>("gK3EX6ZKtKc");
    lib_systemstatemgr.Export<&sceSystemStateMgrVshAutoUpdate>("U1dZXAjkBVo");
    lib_systemstatemgr.Export<&sceSystemStateMgrWaitVshAutoUpdateVerifyDone>("geg26leOsvw");
    lib_systemstatemgr.Export<&sceSystemStateMgrWakeUp>("6gtqLPVTdJY");
    lib_systemstatemgr.Export<&Func_89F262179C22B49E>("ifJiF5witJ4");
    lib_systemstatemgr.Export<&Func_AC8A8FAB4A1696B8>("rIqPq0oWlrg");

    auto& lib_applaunchlink =
        module.AddLibrary("libSceSystemServiceAppLaunchLink", 1, "libSceSystemService");
    lib_applaunchlink.Export<&sceSystemServiceInvokeAppLaunchLink>("rTa0Vp-4nKA");

    auto& lib_closedcaption =
        module.AddLibrary("libSceSystemServiceClosedCaption", 1, "libSceSystemService");
    lib_closedcaption.Export<&sceSystemServiceShowClosedCaptionAdvancedSettings>("uhD7g7zXIQo");
    lib_closedcaption.Export<&sceSystemServiceShowClosedCaptionSettings>("5W6LurzMZaY");

    auto& lib_eyetoeyedistance =
        module.AddLibrary("libSceSystemServiceEyeToEyeDistance", 1, "libSceSystemService");
    lib_eyetoeyedistance.Export<&sceSystemServiceDisablePersonalEyeToEyeDistanceSetting>(
        "Mr1IgQaRff0");
    lib_eyetoeyedistance.Export<&sceSystemServiceEnablePersonalEyeToEyeDistanceSetting>(
        "O3irWUQ2s-g");

    auto& lib_powersavelevel =
        module.AddLibrary("libSceSystemServicePowerSaveLevel", 1, "libSceSystemService");
    lib_powersavelevel.Export<&sceSystemServiceSetPowerSaveLevel>("nT-7-iG55M8");

    auto& lib_forshellcoreonly =
        module.AddLibrary("libSceSystemServiceForShellCoreOnly", 1, "libSceSystemService");
    lib_forshellcoreonly.Export<&sceSystemServiceInitializeForShellCore>("gD4wh2+nuuU");

    auto& lib_padspkrouting =
        module.AddLibrary("libSceSystemServicePadspkRouting", 1, "libSceSystemService");
    lib_padspkrouting.Export<&Func_7C1183FC73629929>("fBGD-HNimSk");

    auto& lib_partyvoice =
        module.AddLibrary("libSceSystemServicePartyVoice", 1, "libSceSystemService");
    lib_partyvoice.Export<&sceSystemServiceDisablePartyVoice>("45QrFvUkrjg");
    lib_partyvoice.Export<&sceSystemServiceReenablePartyVoice>("hU3bSlF2OKs");

    auto& lib_platformprivacy =
        module.AddLibrary("libSceSystemServicePlatformPrivacy", 1, "libSceSystemService");
    lib_platformprivacy.Export<&sceSystemServiceGetPlatformPrivacyDefinitionData>("5u2WeL-PR2w");
    lib_platformprivacy.Export<&sceSystemServiceGetPlatformPrivacyDefinitionVersion>("t5K+IeMVD1Q");
    lib_platformprivacy.Export<&sceSystemServiceGetPlatformPrivacySetting>("hvoLYhc4cq0");

    auto& lib_suspend = module.AddLibrary("libSceSystemServiceSuspend", 1, "libSceSystemService");
    lib_suspend.Export<&sceSystemServiceDeclareReadyForSuspend>("EqcPA3ugRP8");
    lib_suspend.Export<&sceSystemServiceDisableSuspendNotification>("Mi0qwCb+rvo");
    lib_suspend.Export<&sceSystemServiceEnableSuspendNotification>("a5Kjjq6HgcU");

    auto& lib_powercontrol =
        module.AddLibrary("libSceSystemServicePowerControl", 1, "libSceSystemService");
    lib_powercontrol.Export<&sceSystemServiceRequestPowerOff>("d4imyunHryo");
    lib_powercontrol.Export<&sceSystemServiceRequestReboot>("oEJqGsNtFIw");

    auto& lib_ps2emu = module.AddLibrary("libSceSystemServicePs2Emu", 1, "libSceSystemService");
    lib_ps2emu.Export<&sceSystemServiceAddLocalProcessForPs2Emu>("tIdXUhSLyOU");
    lib_ps2emu.Export<&sceSystemServiceGetParentSocketForPs2Emu>("qhPJ1EfqLjQ");
    lib_ps2emu.Export<&sceSystemServiceKillLocalProcessForPs2Emu>("fKqJTnoZ8C8");
    lib_ps2emu.Export<&sceSystemServiceShowImposeMenuForPs2Emu>("YtDk7X3FF08");

    auto& lib_videotoken =
        module.AddLibrary("libSceSystemServiceVideoToken", 1, "libSceSystemService");
    lib_videotoken.Export<&sceSystemServiceSaveVideoToken>("DILuzcvXjGQ");

    auto& lib_psmkit = module.AddLibrary("libSceSystemServicePsmKit", 1, "libSceSystemService");
    lib_psmkit.Export<&sceSystemServiceAddLocalProcessForPsmKit>("cltshBrDLC0");
    lib_psmkit.Export<&sceSystemServiceGetParentSocketForPsmKit>("4ZYuSI8i2aM");
    lib_psmkit.Export<&sceSystemServiceKillLocalProcessForPsmKit>("7cTc7seJLfQ");

    auto& lib_store = module.AddLibrary("libSceSystemServiceStore", 1, "libSceSystemService");
    lib_store.Export<&sceSystemServiceLaunchStore>("Zj5FGJQPFxs");

    auto& lib_telemetry =
        module.AddLibrary("libSceSystemServiceTelemetry", 1, "libSceSystemService");
    lib_telemetry.Export<&sceSystemServiceTelemetrySetData>("3nn7rnOdt1g");

    auto& lib_tournamentmlg =
        module.AddLibrary("libSceSystemServiceTournamentMlg", 1, "libSceSystemService");
    lib_tournamentmlg.Export<&sceSystemServiceLaunchTournamentList>("G5AwzWnHxks");
    lib_tournamentmlg.Export<&Func_C67FC780F5B6F71E>("xn-HgPW29x4");

    auto& lib_udsapp = module.AddLibrary("libSceSystemServiceUdsApp", 1, "libSceSystemService");
    lib_udsapp.Export<&sceSystemServiceLaunchUdsApp>("YNoDjc1BPJI");

    auto& lib_videoservicewebapp =
        module.AddLibrary("libSceSystemServiceVideoServiceWebApp", 1, "libSceSystemService");
    lib_videoservicewebapp.Export<&sceSystemServiceLoadExecVideoServiceWebApp>("AmTvo3RT5ss");

    auto& lib_voicerecognition =
        module.AddLibrary("libSceSystemServiceVoiceRecognition", 1, "libSceSystemService");
    lib_voicerecognition.Export<&sceSystemServiceDisableVoiceRecognition>("d3OnoKtNjGg");
    lib_voicerecognition.Export<&sceSystemServiceReenableVoiceRecognition>("c-aFKhn74h0");

    auto& lib_webbrowser =
        module.AddLibrary("libSceSystemServiceWebBrowser", 1, "libSceSystemService");
    lib_webbrowser.Export<&sceSystemServiceLaunchWebBrowser>("-+3hY+y8bNo");

    auto& lib_youtubeaccountlinkstatus =
        module.AddLibrary("libSceSystemServiceYouTubeAccountLinkStatus", 1, "libSceSystemService");
    lib_youtubeaccountlinkstatus.Export<&sceSystemServiceDisableYouTubeAccountLinkNotification>(
        "axzblV8OvWU");
    lib_youtubeaccountlinkstatus.Export<&sceSystemServiceEnableYouTubeAccountLinkNotification>(
        "y16IXiJfafA");
};

} // namespace Libraries::SystemService
