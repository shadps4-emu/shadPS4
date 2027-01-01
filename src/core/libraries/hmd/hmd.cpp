// SPDX-FileCopyrightText: Copyright 2024-2027 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "common/elf_info.h"
#include "common/logging.h"
#include "core/libraries/error_codes.h"
#include "core/libraries/hmd/hmd.h"
#include "core/libraries/hmd/hmd_error.h"
#include "core/libraries/kernel/process.h"
#include "core/libraries/libs.h"

namespace Libraries::Hmd {

static bool g_library_initialized = false;
static s32 g_firmware_version = 0;
static s32 g_internal_handle = 0;
static Libraries::UserService::OrbisUserServiceUserId g_user_id = -1;

s32 PS4_SYSV_ABI sceHmdInitialize(const OrbisHmdInitializeParam* param) {
    if (g_library_initialized) {
        return ORBIS_HMD_ERROR_ALREADY_INITIALIZED;
    }
    if (param == nullptr) {
        return ORBIS_HMD_ERROR_PARAMETER_NULL;
    }
    LOG_WARNING(Lib_Hmd, "PSVR headsets are not supported yet");
    if (param->reserved0 != nullptr) {
        sceHmdDistortionInitialize(param->reserved0);
    }
    g_library_initialized = true;
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceHmdInitialize315(const OrbisHmdInitializeParam* param) {
    if (g_library_initialized) {
        return ORBIS_HMD_ERROR_ALREADY_INITIALIZED;
    }
    if (param == nullptr) {
        return ORBIS_HMD_ERROR_PARAMETER_NULL;
    }
    LOG_WARNING(Lib_Hmd, "PSVR headsets are not supported yet");
    g_library_initialized = true;
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceHmdOpen(Libraries::UserService::OrbisUserServiceUserId user_id, s32 type,
                            s32 index, OrbisHmdOpenParam* param) {
    LOG_DEBUG(Lib_Hmd, "called");
    if (!g_library_initialized) {
        return ORBIS_HMD_ERROR_NOT_INITIALIZED;
    }
    if (type != 0 || index != 0 || param != nullptr) {
        return ORBIS_HMD_ERROR_PARAMETER_INVALID;
    }
    if (g_internal_handle != 0) {
        return ORBIS_HMD_ERROR_ALREADY_OPENED;
    }
    if (user_id == Libraries::UserService::ORBIS_USER_SERVICE_USER_ID_INVALID ||
        user_id == Libraries::UserService::ORBIS_USER_SERVICE_USER_ID_SYSTEM) {
        return ORBIS_HMD_ERROR_PARAMETER_INVALID;
    }

    // Return positive value representing handle.
    // Internal libSceVrTracker logic requires this handle to be different from other devices.
    g_user_id = user_id;
    g_internal_handle = 0xf000000;
    return g_internal_handle;
}

s32 PS4_SYSV_ABI sceHmdGet2DEyeOffset(s32 handle, OrbisHmdEyeOffset* left_offset,
                                      OrbisHmdEyeOffset* right_offset) {
    LOG_DEBUG(Lib_Hmd, "called");
    if (!g_library_initialized) {
        return ORBIS_HMD_ERROR_NOT_INITIALIZED;
    }
    if (handle != g_internal_handle) {
        return ORBIS_HMD_ERROR_HANDLE_INVALID;
    }
    if (g_firmware_version >= Common::ElfInfo::FW_450) {
        // Due to some faulty in-library checks, a missing headset results in this error
        // instead of the expected ORBIS_HMD_ERROR_DEVICE_DISCONNECTED error.
        return ORBIS_HMD_ERROR_HANDLE_INVALID;
    }
    if (left_offset == nullptr || right_offset == nullptr) {
        return ORBIS_HMD_ERROR_PARAMETER_NULL;
    }

    // Return default values
    left_offset->offset_x = -0.0315;
    left_offset->offset_y = 0;
    left_offset->offset_z = 0;
    right_offset->offset_x = 0.0315;
    right_offset->offset_y = 0;
    right_offset->offset_z = 0;

    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceHmdGetAssyError(void* data) {
    LOG_DEBUG(Lib_Hmd, "called");
    if (data == nullptr) {
        return ORBIS_HMD_ERROR_PARAMETER_NULL;
    }
    if (!g_library_initialized) {
        return ORBIS_HMD_ERROR_NOT_INITIALIZED;
    }

    return ORBIS_HMD_ERROR_DEVICE_DISCONNECTED;
}

s32 PS4_SYSV_ABI sceHmdGetDeviceInformation(OrbisHmdDeviceInformation* info) {
    LOG_DEBUG(Lib_Hmd, "called");
    if (info == nullptr) {
        return ORBIS_HMD_ERROR_PARAMETER_NULL;
    }
    if (!g_library_initialized) {
        return ORBIS_HMD_ERROR_NOT_INITIALIZED;
    }

    memset(info, 0, sizeof(OrbisHmdDeviceInformation));
    info->status = OrbisHmdDeviceStatus::ORBIS_HMD_DEVICE_STATUS_NOT_DETECTED;
    info->user_id = g_user_id;
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceHmdGetDeviceInformationByHandle(s32 handle, OrbisHmdDeviceInformation* info) {
    LOG_DEBUG(Lib_Hmd, "called");
    if (handle != g_internal_handle) {
        return ORBIS_HMD_ERROR_HANDLE_INVALID;
    }
    if (g_firmware_version >= Common::ElfInfo::FW_450) {
        // Due to some faulty in-library checks, a missing headset results in this error
        // instead of the expected ORBIS_HMD_ERROR_DEVICE_DISCONNECTED error.
        return ORBIS_HMD_ERROR_HANDLE_INVALID;
    }
    if (info == nullptr) {
        return ORBIS_HMD_ERROR_PARAMETER_NULL;
    }
    if (!g_library_initialized) {
        return ORBIS_HMD_ERROR_NOT_INITIALIZED;
    }

    memset(info, 0, sizeof(OrbisHmdDeviceInformation));
    info->status = OrbisHmdDeviceStatus::ORBIS_HMD_DEVICE_STATUS_NOT_DETECTED;
    info->user_id = g_user_id;
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceHmdGetFieldOfView(s32 handle, OrbisHmdFieldOfView* field_of_view) {
    LOG_DEBUG(Lib_Hmd, "called");
    if (field_of_view == nullptr) {
        return ORBIS_HMD_ERROR_PARAMETER_NULL;
    }
    if (handle != g_internal_handle) {
        return ORBIS_HMD_ERROR_HANDLE_INVALID;
    }
    if (g_firmware_version >= Common::ElfInfo::FW_450) {
        // Due to some faulty in-library checks, a missing headset results in this error
        // instead of the expected ORBIS_HMD_ERROR_DEVICE_DISCONNECTED error.
        return ORBIS_HMD_ERROR_HANDLE_INVALID;
    }
    if (!g_library_initialized) {
        return ORBIS_HMD_ERROR_NOT_INITIALIZED;
    }

    // These values are a hardcoded return when a headset is connected.
    // Leaving this here for future developers.
    // field_of_view->tan_out = 1.20743;
    // field_of_view->tan_in = 1.181346;
    // field_of_view->tan_top = 1.262872;
    // field_of_view->tan_bottom = 1.262872;

    // Fails internally due to some internal library checks that break without a connected headset.
    return ORBIS_HMD_ERROR_HANDLE_INVALID;
}

s32 PS4_SYSV_ABI sceHmdGetInertialSensorData(s32 handle, void* data, s32 unk) {
    LOG_ERROR(Lib_Hmd, "(STUBBED) called");
    if (!g_library_initialized) {
        return ORBIS_HMD_ERROR_NOT_INITIALIZED;
    }
    if (handle != g_internal_handle) {
        return ORBIS_HMD_ERROR_HANDLE_INVALID;
    }
    if (g_firmware_version >= Common::ElfInfo::FW_450) {
        // Due to some faulty in-library checks, a missing headset results in this error
        // instead of the expected ORBIS_HMD_ERROR_DEVICE_DISCONNECTED error.
        return ORBIS_HMD_ERROR_HANDLE_INVALID;
    }

    return ORBIS_HMD_ERROR_DEVICE_DISCONNECTED;
}

s32 PS4_SYSV_ABI sceHmdClose(s32 handle) {
    LOG_DEBUG(Lib_Hmd, "called");
    if (!g_library_initialized) {
        return ORBIS_HMD_ERROR_NOT_INITIALIZED;
    }
    if (handle != g_internal_handle) {
        return ORBIS_HMD_ERROR_HANDLE_INVALID;
    }

    g_internal_handle = 0;
    g_user_id = -1;
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceHmdTerminate() {
    LOG_DEBUG(Lib_Hmd, "called");
    if (!g_library_initialized) {
        return ORBIS_HMD_ERROR_NOT_INITIALIZED;
    }
    sceHmdDistortionTerminate();
    g_library_initialized = false;
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceHmdInternal3dAudioClose() {
    LOG_ERROR(Lib_Hmd, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceHmdInternal3dAudioOpen() {
    LOG_ERROR(Lib_Hmd, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceHmdInternal3dAudioSendData() {
    LOG_ERROR(Lib_Hmd, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceHmdInternalAnotherScreenClose() {
    LOG_ERROR(Lib_Hmd, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceHmdInternalAnotherScreenGetAudioStatus() {
    LOG_ERROR(Lib_Hmd, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceHmdInternalAnotherScreenGetFadeState() {
    LOG_ERROR(Lib_Hmd, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceHmdInternalAnotherScreenGetVideoStatus() {
    LOG_ERROR(Lib_Hmd, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceHmdInternalAnotherScreenOpen() {
    LOG_ERROR(Lib_Hmd, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceHmdInternalAnotherScreenSendAudio() {
    LOG_ERROR(Lib_Hmd, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceHmdInternalAnotherScreenSendVideo() {
    LOG_ERROR(Lib_Hmd, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceHmdInternalAnotherScreenSetFadeAndSwitch() {
    LOG_ERROR(Lib_Hmd, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceHmdInternalBindDeviceWithUserId() {
    LOG_ERROR(Lib_Hmd, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceHmdInternalCheckDeviceModelMk3() {
    LOG_ERROR(Lib_Hmd, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceHmdInternalCheckS3dPassModeAvailable() {
    LOG_ERROR(Lib_Hmd, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceHmdInternalCrashReportCancel() {
    LOG_ERROR(Lib_Hmd, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceHmdInternalCrashReportClose() {
    LOG_ERROR(Lib_Hmd, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceHmdInternalCrashReportOpen() {
    LOG_ERROR(Lib_Hmd, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceHmdInternalCrashReportReadData() {
    LOG_ERROR(Lib_Hmd, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceHmdInternalCrashReportReadDataSize() {
    LOG_ERROR(Lib_Hmd, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceHmdInternalCreateSharedMemory() {
    LOG_ERROR(Lib_Hmd, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceHmdInternalDfuCheckAfterPvt() {
    LOG_ERROR(Lib_Hmd, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceHmdInternalDfuCheckPartialUpdateAvailable() {
    LOG_ERROR(Lib_Hmd, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceHmdInternalDfuClose() {
    LOG_ERROR(Lib_Hmd, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceHmdInternalDfuGetStatus() {
    LOG_ERROR(Lib_Hmd, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceHmdInternalDfuOpen() {
    LOG_ERROR(Lib_Hmd, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceHmdInternalDfuReset() {
    LOG_ERROR(Lib_Hmd, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceHmdInternalDfuSend() {
    LOG_ERROR(Lib_Hmd, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceHmdInternalDfuSendSize() {
    LOG_ERROR(Lib_Hmd, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceHmdInternalDfuSetMode() {
    LOG_ERROR(Lib_Hmd, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceHmdInternalDfuStart() {
    LOG_ERROR(Lib_Hmd, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceHmdInternalEventInitialize() {
    LOG_ERROR(Lib_Hmd, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceHmdInternalGetBrightness() {
    LOG_ERROR(Lib_Hmd, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceHmdInternalGetCrashDumpInfo() {
    LOG_ERROR(Lib_Hmd, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceHmdInternalGetDebugMode() {
    LOG_ERROR(Lib_Hmd, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceHmdInternalGetDebugSocialScreenMode() {
    LOG_ERROR(Lib_Hmd, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceHmdInternalGetDebugTextMode() {
    LOG_ERROR(Lib_Hmd, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceHmdInternalGetDefaultLedData() {
    LOG_ERROR(Lib_Hmd, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceHmdInternalGetDemoMode() {
    LOG_ERROR(Lib_Hmd, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceHmdInternalGetDeviceInformation() {
    LOG_ERROR(Lib_Hmd, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceHmdInternalGetDeviceInformationByHandle() {
    LOG_ERROR(Lib_Hmd, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceHmdInternalGetDeviceStatus(OrbisHmdDeviceStatus* status) {
    LOG_DEBUG(Lib_Hmd, "called");
    if (status == nullptr) {
        return ORBIS_HMD_ERROR_PARAMETER_NULL;
    }
    // Internal function fails with error DEVICE_DISCONNECTED
    *status = OrbisHmdDeviceStatus::ORBIS_HMD_DEVICE_STATUS_NOT_DETECTED;
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceHmdInternalGetEyeStatus() {
    LOG_ERROR(Lib_Hmd, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceHmdInternalGetHmuOpticalParam() {
    LOG_ERROR(Lib_Hmd, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceHmdInternalGetHmuPowerStatusForDebug() {
    LOG_ERROR(Lib_Hmd, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceHmdInternalGetHmuSerialNumber() {
    LOG_ERROR(Lib_Hmd, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceHmdInternalGetIPD() {
    LOG_ERROR(Lib_Hmd, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceHmdInternalGetIpdSettingEnableForSystemService() {
    LOG_ERROR(Lib_Hmd, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceHmdInternalGetPuBuildNumber() {
    LOG_ERROR(Lib_Hmd, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceHmdInternalGetPuPositionParam() {
    LOG_ERROR(Lib_Hmd, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceHmdInternalGetPuRevision() {
    LOG_ERROR(Lib_Hmd, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceHmdInternalGetPUSerialNumber() {
    LOG_ERROR(Lib_Hmd, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceHmdInternalGetPUVersion() {
    LOG_ERROR(Lib_Hmd, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceHmdInternalGetRequiredPUPVersion() {
    LOG_ERROR(Lib_Hmd, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceHmdInternalGetStatusReport() {
    LOG_ERROR(Lib_Hmd, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceHmdInternalGetTv4kCapability() {
    LOG_ERROR(Lib_Hmd, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceHmdInternalGetVirtualDisplayDepth() {
    LOG_ERROR(Lib_Hmd, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceHmdInternalGetVirtualDisplayHeight() {
    LOG_ERROR(Lib_Hmd, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceHmdInternalGetVirtualDisplaySize() {
    LOG_ERROR(Lib_Hmd, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceHmdInternalGetVr2dData() {
    LOG_ERROR(Lib_Hmd, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceHmdInternalIsCommonDlgMiniAppVr2d() {
    LOG_ERROR(Lib_Hmd, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceHmdInternalIsCommonDlgVr2d() {
    LOG_ERROR(Lib_Hmd, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceHmdInternalIsGameVr2d() {
    LOG_ERROR(Lib_Hmd, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceHmdInternalIsMiniAppVr2d() {
    LOG_ERROR(Lib_Hmd, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceHmdInternalMapSharedMemory() {
    LOG_ERROR(Lib_Hmd, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceHmdInternalMirroringModeSetAspect() {
    LOG_ERROR(Lib_Hmd, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceHmdInternalMirroringModeSetAspectDebug() {
    LOG_ERROR(Lib_Hmd, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceHmdInternalMmapGetCount() {
    LOG_ERROR(Lib_Hmd, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceHmdInternalMmapGetModeId() {
    LOG_ERROR(Lib_Hmd, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceHmdInternalMmapGetSensorCalibrationData() {
    LOG_ERROR(Lib_Hmd, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceHmdInternalMmapIsConnect() {
    LOG_DEBUG(Lib_Hmd, "called");
    // Returns 0 when device is disconnected.
    return 0;
}

s32 PS4_SYSV_ABI sceHmdInternalPushVr2dData() {
    LOG_ERROR(Lib_Hmd, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceHmdInternalRegisterEventCallback() {
    LOG_ERROR(Lib_Hmd, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceHmdInternalResetInertialSensor() {
    LOG_ERROR(Lib_Hmd, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceHmdInternalResetLedForVrTracker() {
    LOG_ERROR(Lib_Hmd, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceHmdInternalResetLedForVsh() {
    LOG_ERROR(Lib_Hmd, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceHmdInternalSeparateModeClose() {
    LOG_ERROR(Lib_Hmd, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceHmdInternalSeparateModeGetAudioStatus() {
    LOG_ERROR(Lib_Hmd, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceHmdInternalSeparateModeGetVideoStatus() {
    LOG_ERROR(Lib_Hmd, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceHmdInternalSeparateModeOpen() {
    LOG_ERROR(Lib_Hmd, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceHmdInternalSeparateModeSendAudio() {
    LOG_ERROR(Lib_Hmd, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceHmdInternalSeparateModeSendVideo() {
    LOG_ERROR(Lib_Hmd, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceHmdInternalSetBrightness() {
    LOG_ERROR(Lib_Hmd, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceHmdInternalSetCrashReportCommand() {
    LOG_ERROR(Lib_Hmd, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceHmdInternalSetDebugGpo() {
    LOG_ERROR(Lib_Hmd, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceHmdInternalSetDebugMode() {
    LOG_ERROR(Lib_Hmd, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceHmdInternalSetDebugSocialScreenMode() {
    LOG_ERROR(Lib_Hmd, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceHmdInternalSetDebugTextMode() {
    LOG_ERROR(Lib_Hmd, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceHmdInternalSetDefaultLedData() {
    LOG_ERROR(Lib_Hmd, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceHmdInternalSetDemoMode() {
    LOG_ERROR(Lib_Hmd, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceHmdInternalSetDeviceConnection() {
    LOG_ERROR(Lib_Hmd, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceHmdInternalSetForcedCrash() {
    LOG_ERROR(Lib_Hmd, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceHmdInternalSetHmuPowerControl() {
    LOG_ERROR(Lib_Hmd, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceHmdInternalSetHmuPowerControlForDebug() {
    LOG_ERROR(Lib_Hmd, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceHmdInternalSetIPD() {
    LOG_ERROR(Lib_Hmd, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceHmdInternalSetIpdSettingEnableForSystemService() {
    LOG_ERROR(Lib_Hmd, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceHmdInternalSetLedOn() {
    LOG_ERROR(Lib_Hmd, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceHmdInternalSetM2LedBrightness() {
    LOG_ERROR(Lib_Hmd, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceHmdInternalSetM2LedOn() {
    LOG_ERROR(Lib_Hmd, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceHmdInternalSetPortConnection() {
    LOG_ERROR(Lib_Hmd, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceHmdInternalSetPortStatus() {
    LOG_ERROR(Lib_Hmd, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceHmdInternalSetS3dPassMode() {
    LOG_ERROR(Lib_Hmd, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceHmdInternalSetSidetone() {
    LOG_ERROR(Lib_Hmd, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceHmdInternalSetUserType() {
    LOG_ERROR(Lib_Hmd, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceHmdInternalSetVirtualDisplayDepth() {
    LOG_ERROR(Lib_Hmd, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceHmdInternalSetVirtualDisplayHeight() {
    LOG_ERROR(Lib_Hmd, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceHmdInternalSetVirtualDisplaySize() {
    LOG_ERROR(Lib_Hmd, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceHmdInternalSetVRMode() {
    LOG_ERROR(Lib_Hmd, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceHmdInternalSocialScreenGetFadeState() {
    LOG_ERROR(Lib_Hmd, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceHmdInternalSocialScreenSetFadeAndSwitch() {
    LOG_ERROR(Lib_Hmd, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceHmdInternalSocialScreenSetOutput() {
    LOG_ERROR(Lib_Hmd, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI Func_202D0D1A687FCD2F() {
    LOG_ERROR(Lib_Hmd, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI Func_358DBF818A3D8A12() {
    LOG_ERROR(Lib_Hmd, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceHmdInternalCommonDlgSetVr2dEnable() {
    LOG_ERROR(Lib_Hmd, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI Func_63D403167DC08CF0() {
    LOG_ERROR(Lib_Hmd, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI Func_69383B2B4E3AEABF(s32 handle, void* data, s32 unk) {
    LOG_ERROR(Lib_Hmd, "(STUBBED) called");
    if (!g_library_initialized) {
        return ORBIS_HMD_ERROR_NOT_INITIALIZED;
    }
    if (handle != g_internal_handle) {
        return ORBIS_HMD_ERROR_HANDLE_INVALID;
    }
    if (g_firmware_version >= Common::ElfInfo::FW_450) {
        // Due to some faulty in-library checks, a missing headset results in this error
        // instead of the expected ORBIS_HMD_ERROR_DEVICE_DISCONNECTED error.
        return ORBIS_HMD_ERROR_HANDLE_INVALID;
    }

    return ORBIS_HMD_ERROR_DEVICE_DISCONNECTED;
}

s32 PS4_SYSV_ABI sceHmdInternalCommonDlgMiniAppSetVr2dEnable() {
    LOG_ERROR(Lib_Hmd, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceHmdSetVr2dEnable() {
    LOG_ERROR(Lib_Hmd, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI Func_9952277839236BA7() {
    LOG_ERROR(Lib_Hmd, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI Func_9A276E739E54EEAF() {
    // Stubbed on real hardware.
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceHmdInternalSetTVOutputSource() {
    // Stubbed on real hardware.
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI Func_A31F4DA8B3BD2E12() {
    LOG_ERROR(Lib_Hmd, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI Func_A92D7C23AC364993() {
    LOG_ERROR(Lib_Hmd, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI Func_ADCCC25CB876FDBE() {
    // Stubbed on real hardware.
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI Func_B16652641FE69F0E() {
    LOG_ERROR(Lib_Hmd, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI Func_FC193BD653F2AF2E() {
    LOG_ERROR(Lib_Hmd, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceHmdInternalGetHmuOledPanelVersion() {
    LOG_ERROR(Lib_Hmd, "(STUBBED) called");
    return ORBIS_OK;
}

void RegisterLib(HleModuleDefinition& module) {
    g_firmware_version = Core::GetGuestCompiledSdkVersion();
    auto& lib = module.AddLibrary("libSceHmd", 1, "libSceHmd");
    lib.Export<&sceHmdClose>("6biw1XHTSqQ");
    lib.Export<&sceHmdGet2DEyeOffset>("BWY-qKM5hxE");
    lib.Export<&sceHmdGetAssyError>("Yx+CuF11D3Q");
    lib.Export<&sceHmdGetDeviceInformation>("thDt9upZlp8");
    lib.Export<&sceHmdGetDeviceInformationByHandle>("1pxQfif1rkE");
    lib.Export<&sceHmdGetFieldOfView>("NPQwYFqi0bs");
    lib.Export<&sceHmdGetInertialSensorData>("rU3HK9Q0r8o");
    lib.Export<&sceHmdInitialize>("K4KnH0QkT2c");
    lib.Export<&sceHmdInitialize315>("s-J66ar9g50");
    lib.Export<&sceHmdInternal3dAudioClose>("riPQfAdebHk");
    lib.Export<&sceHmdInternal3dAudioOpen>("wHnZU1qtiqw");
    lib.Export<&sceHmdInternal3dAudioSendData>("NuEjeN8WCBA");
    lib.Export<&sceHmdInternalAnotherScreenClose>("QasPTUPWVZE");
    lib.Export<&sceHmdInternalAnotherScreenGetAudioStatus>("Wr5KVtyVDG0");
    lib.Export<&sceHmdInternalAnotherScreenGetFadeState>("whRxl6Hhrzg");
    lib.Export<&sceHmdInternalAnotherScreenGetVideoStatus>("w8BEUsIYn8w");
    lib.Export<&sceHmdInternalAnotherScreenOpen>("0cQDAbkOt2A");
    lib.Export<&sceHmdInternalAnotherScreenSendAudio>("Asczi8gw1NM");
    lib.Export<&sceHmdInternalAnotherScreenSendVideo>("6+v7m1vwE+0");
    lib.Export<&sceHmdInternalAnotherScreenSetFadeAndSwitch>("E0BLvy57IiQ");
    lib.Export<&sceHmdInternalBindDeviceWithUserId>("UTqrWB+1+SU");
    lib.Export<&sceHmdInternalCheckDeviceModelMk3>("ego1YdqNGpI");
    lib.Export<&sceHmdInternalCheckS3dPassModeAvailable>("WR7XsLdjcqQ");
    lib.Export<&sceHmdInternalCrashReportCancel>("eMI1Hq+NEwY");
    lib.Export<&sceHmdInternalCrashReportClose>("dI3StPLQlMM");
    lib.Export<&sceHmdInternalCrashReportOpen>("lqPT-Bf1s4I");
    lib.Export<&sceHmdInternalCrashReportReadData>("QxhJs6zHUmU");
    lib.Export<&sceHmdInternalCrashReportReadDataSize>("A2jWOLPzHHE");
    lib.Export<&sceHmdInternalCreateSharedMemory>("E9scVxt0DNg");
    lib.Export<&sceHmdInternalDfuCheckAfterPvt>("6RclvsKxr3I");
    lib.Export<&sceHmdInternalDfuCheckPartialUpdateAvailable>("cE99PJR6b8w");
    lib.Export<&sceHmdInternalDfuClose>("SuE90Qscg0s");
    lib.Export<&sceHmdInternalDfuGetStatus>("5f-6lp7L5cY");
    lib.Export<&sceHmdInternalDfuOpen>("dv2RqD7ZBd4");
    lib.Export<&sceHmdInternalDfuReset>("pN0HjRU86Jo");
    lib.Export<&sceHmdInternalDfuSend>("mdc++HCXSsQ");
    lib.Export<&sceHmdInternalDfuSendSize>("gjyqnphjGZE");
    lib.Export<&sceHmdInternalDfuSetMode>("bl4MkWNLxKs");
    lib.Export<&sceHmdInternalDfuStart>("a1LmvXhZ6TM");
    lib.Export<&sceHmdInternalEventInitialize>("+UzzSnc0z9A");
    lib.Export<&sceHmdInternalGetBrightness>("uQc9P8Hrr6U");
    lib.Export<&sceHmdInternalGetCrashDumpInfo>("nK1g+MwMV10");
    lib.Export<&sceHmdInternalGetDebugMode>("L5WZgOTw41Y");
    lib.Export<&sceHmdInternalGetDebugSocialScreenMode>("3w8SkMfCHY0");
    lib.Export<&sceHmdInternalGetDebugTextMode>("1Xmb76MHXug");
    lib.Export<&sceHmdInternalGetDefaultLedData>("S0ITgPRkfUg");
    lib.Export<&sceHmdInternalGetDemoMode>("mxjolbeBa78");
    lib.Export<&sceHmdInternalGetDeviceInformation>("RFIi20Wp9j0");
    lib.Export<&sceHmdInternalGetDeviceInformationByHandle>("P04LQJQZ43Y");
    lib.Export<&sceHmdInternalGetDeviceStatus>("PPCqsD8B5uM");
    lib.Export<&sceHmdInternalGetEyeStatus>("-u82z1UhOq4");
    lib.Export<&sceHmdInternalGetHmuOpticalParam>("iINSFzCIaB8");
    lib.Export<&sceHmdInternalGetHmuPowerStatusForDebug>("Csuvq2MMXHU");
    lib.Export<&sceHmdInternalGetHmuSerialNumber>("UhFPniZvm8U");
    lib.Export<&Func_69383B2B4E3AEABF>("aTg7K0466r8");
    lib.Export<&sceHmdInternalGetIPD>("9exeDpk7JU8");
    lib.Export<&sceHmdInternalGetIpdSettingEnableForSystemService>("yNtYRsxZ6-A");
    lib.Export<&sceHmdInternalGetPuBuildNumber>("EKn+IFVsz0M");
    lib.Export<&sceHmdInternalGetPuPositionParam>("AxQ6HtktYfQ");
    lib.Export<&sceHmdInternalGetPuRevision>("ynKv9QCSbto");
    lib.Export<&sceHmdInternalGetPUSerialNumber>("3jcyx7XOm7A");
    lib.Export<&sceHmdInternalGetPUVersion>("+PDyXnclP5w");
    lib.Export<&sceHmdInternalGetRequiredPUPVersion>("67q17ERGBuw");
    lib.Export<&sceHmdInternalGetStatusReport>("uGyN1CkvwYU");

    lib.Export<&sceHmdInternalGetTv4kCapability>("p9lSvZujLuo");
    lib.Export<&sceHmdInternalGetVirtualDisplayDepth>("-Z+-9u98m9o");
    lib.Export<&sceHmdInternalGetVirtualDisplayHeight>("df+b0FQnnVQ");
    lib.Export<&sceHmdInternalGetVirtualDisplaySize>("i6yROd9ygJs");
    lib.Export<&sceHmdInternalGetVr2dData>("Aajiktl6JXU");
    lib.Export<&sceHmdInternalIsCommonDlgMiniAppVr2d>("GwFVF2KkIT4");
    lib.Export<&sceHmdInternalIsCommonDlgVr2d>("LWQpWHOSUvk");
    lib.Export<&sceHmdInternalIsGameVr2d>("YiIVBPLxmfE");
    lib.Export<&sceHmdInternalIsMiniAppVr2d>("LMlWs+oKHTg");
    lib.Export<&sceHmdInternalMapSharedMemory>("nBv4CKUGX0Y");
    lib.Export<&sceHmdInternalMirroringModeSetAspect>("4hTD8I3CyAk");
    lib.Export<&sceHmdInternalMirroringModeSetAspectDebug>("EJwPtSSZykY");
    lib.Export<&sceHmdInternalMmapGetCount>("r7f7M5q3snU");
    lib.Export<&sceHmdInternalMmapGetModeId>("gCjTEtEsOOw");
    lib.Export<&sceHmdInternalMmapGetSensorCalibrationData>("HAr740Mt9Hs");
    lib.Export<&sceHmdInternalMmapIsConnect>("1PNiQR-7L6k");
    lib.Export<&sceHmdInternalPushVr2dData>("9-jaAXUNG-A");
    lib.Export<&sceHmdInternalRegisterEventCallback>("1gkbLH5+kxU");
    lib.Export<&sceHmdInternalResetInertialSensor>("6kHBllapJas");
    lib.Export<&sceHmdInternalResetLedForVrTracker>("k1W6RPkd0mc");
    lib.Export<&sceHmdInternalResetLedForVsh>("dp1wu22jSGc");
    lib.Export<&sceHmdInternalSeparateModeClose>("d2TeoKeqM5U");
    lib.Export<&sceHmdInternalSeparateModeGetAudioStatus>("WxsnAsjPF7Q");
    lib.Export<&sceHmdInternalSeparateModeGetVideoStatus>("eOOeG9SpEuc");
    lib.Export<&sceHmdInternalSeparateModeOpen>("gA4Xnn+NSGk");
    lib.Export<&sceHmdInternalSeparateModeSendAudio>("stQ7AsondmE");
    lib.Export<&sceHmdInternalSeparateModeSendVideo>("jfnS-OoDayM");
    lib.Export<&sceHmdInternalSetBrightness>("roHN4ml+tB8");
    lib.Export<&sceHmdInternalSetCrashReportCommand>("0z2qLqedQH0");
    lib.Export<&sceHmdInternalSetDebugGpo>("xhx5rVZEpnw");
    lib.Export<&sceHmdInternalSetDebugMode>("e7laRxRGCHc");
    lib.Export<&sceHmdInternalSetDebugSocialScreenMode>("CRyJ7Q-ap3g");
    lib.Export<&sceHmdInternalSetDebugTextMode>("dG4XPW4juU4");
    lib.Export<&sceHmdInternalSetDefaultLedData>("rAXmGoO-VmE");
    lib.Export<&sceHmdInternalSetDemoMode>("lu9I7jnUvWQ");
    lib.Export<&sceHmdInternalSetDeviceConnection>("hyATMTuQSoQ");
    lib.Export<&sceHmdInternalSetForcedCrash>("c4mSi64bXUw");
    lib.Export<&sceHmdInternalSetHmuPowerControl>("U9kPT4g1mFE");
    lib.Export<&sceHmdInternalSetHmuPowerControlForDebug>("dX-MVpXIPwQ");
    lib.Export<&sceHmdInternalSetIPD>("4KIjvAf8PCA");
    lib.Export<&sceHmdInternalSetIpdSettingEnableForSystemService>("NbxTfUKO184");
    lib.Export<&sceHmdInternalSetLedOn>("NnRKjf+hxW4");
    lib.Export<&sceHmdInternalSetM2LedBrightness>("4AP0X9qGhqw");
    lib.Export<&sceHmdInternalSetM2LedOn>("Mzzz2HPWM+8");
    lib.Export<&sceHmdInternalSetPortConnection>("LkBkse9Pit0");
    lib.Export<&sceHmdInternalSetPortStatus>("v243mvYg0Y0");
    lib.Export<&sceHmdInternalSetS3dPassMode>("EwXvkZpo9Go");
    lib.Export<&sceHmdInternalSetSidetone>("g3DKNOy1tYw");
    lib.Export<&sceHmdInternalSetUserType>("mjMsl838XM8");
    lib.Export<&sceHmdInternalSetVirtualDisplayDepth>("8IS0KLkDNQY");
    lib.Export<&sceHmdInternalSetVirtualDisplayHeight>("afhK5KcJOJY");
    lib.Export<&sceHmdInternalSetVirtualDisplaySize>("+zPvzIiB+BU");
    lib.Export<&sceHmdInternalSetVRMode>("9z8Lc64NF1c");
    lib.Export<&sceHmdInternalSocialScreenGetFadeState>("s5EqYh5kbwM");
    lib.Export<&sceHmdInternalSocialScreenSetFadeAndSwitch>("a1LMFZtK9b0");
    lib.Export<&sceHmdInternalSocialScreenSetOutput>("-6FjKlMA+Yc");
    lib.Export<&sceHmdOpen>("d2g5Ij7EUzo");
    lib.Export<&sceHmdTerminate>("z-RMILqP6tE");
    lib.Export<&Func_202D0D1A687FCD2F>("IC0NGmh-zS8");
    lib.Export<&Func_358DBF818A3D8A12>("NY2-gYo9ihI");
    lib.Export<&sceHmdInternalCommonDlgSetVr2dEnable>("XMutp2-o9A4");
    lib.Export<&Func_63D403167DC08CF0>("Y9QDFn3AjPA");
    lib.Export<&sceHmdInternalCommonDlgMiniAppSetVr2dEnable>("eRVgwy9PbWg");
    lib.Export<&sceHmdSetVr2dEnable>("fJVZYeqFttM");

    lib.Export<&Func_9952277839236BA7>("mVIneDkja6c");
    lib.Export<&Func_9A276E739E54EEAF>("miduc55U7q8");
    lib.Export<&sceHmdInternalSetTVOutputSource>("nlAZlOKJy+c");
    lib.Export<&Func_A31F4DA8B3BD2E12>("ox9NqLO9LhI");
    lib.Export<&Func_A92D7C23AC364993>("qS18I6w2SZM");
    lib.Export<&Func_ADCCC25CB876FDBE>("rczCXLh2-b4");
    lib.Export<&Func_B16652641FE69F0E>("sWZSZB-mnw4");
    lib.Export<&Func_FC193BD653F2AF2E>("-Bk71lPyry4");
    lib.Export<&sceHmdInternalGetHmuOledPanelVersion>("-y4OUwFf4jE");

    RegisterDistortion(module);
    RegisterReprojection(module);
};

} // namespace Libraries::Hmd