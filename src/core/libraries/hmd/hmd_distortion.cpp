// SPDX-FileCopyrightText: Copyright 2024-2027 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "common/logging.h"
#include "core/libraries/error_codes.h"
#include "core/libraries/hmd/hmd.h"
#include "core/libraries/hmd/hmd_error.h"
#include "core/libraries/libs.h"

namespace Libraries::Hmd {

static bool g_library_initialized = false;

s32 PS4_SYSV_ABI sceHmdDistortionInitialize(void* reserved) {
    LOG_ERROR(Lib_Hmd, "(STUBBED) called");
    g_library_initialized = true;
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceHmdDistortionGet2dVrCommand() {
    LOG_ERROR(Lib_Hmd, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceHmdDistortionGetCompoundEyeCorrectionCommand() {
    // Stubbed on real hardware.
    return ORBIS_HMD_ERROR_PARAMETER_INVALID;
}

s32 PS4_SYSV_ABI sceHmdDistortionGetCorrectionCommand() {
    LOG_ERROR(Lib_Hmd, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceHmdDistortionGetWideNearCorrectionCommand() {
    LOG_ERROR(Lib_Hmd, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceHmdDistortionGetWorkMemoryAlign() {
    return 0x400;
}

s32 PS4_SYSV_ABI sceHmdDistortionGetWorkMemorySize() {
    return 0x20000;
}

s32 PS4_SYSV_ABI sceHmdDistortionSetOutputMinColor() {
    LOG_ERROR(Lib_Hmd, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI Func_B26430EA74FC3DC0() {
    // Stubbed on real hardware.
    return ORBIS_HMD_ERROR_PARAMETER_INVALID;
}

s32 PS4_SYSV_ABI sceHmdGetDistortionParams() {
    LOG_ERROR(Lib_Hmd, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceHmdDistortionTerminate() {
    // Internal (non-exported) library function for terminating the distortion sub-library.
    if (!g_library_initialized) {
        return ORBIS_HMD_ERROR_NOT_INITIALIZED;
    }
    g_library_initialized = false;
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI Func_B614F290B67FB59B() {
    LOG_ERROR(Lib_Hmd, "(STUBBED) called");
    return ORBIS_OK;
}

void RegisterDistortion(HleModuleDefinition& module) {
    auto& lib_distortion = module.AddLibrary("libSceHmdDistortion", 1, "libSceHmd");
    lib_distortion.Export<&sceHmdDistortionGet2dVrCommand>("gEokC+OGI8g");
    lib_distortion.Export<&sceHmdDistortionGetCompoundEyeCorrectionCommand>("ER2ar8yUmbk");
    lib_distortion.Export<&sceHmdDistortionGetCorrectionCommand>("HT8qWOTOGmo");
    lib_distortion.Export<&sceHmdDistortionGetWideNearCorrectionCommand>("Vkkhy8RFIuk");
    lib_distortion.Export<&sceHmdDistortionGetWorkMemoryAlign>("1cS7W5J-v3k");
    lib_distortion.Export<&sceHmdDistortionGetWorkMemorySize>("36xDKk+Hw7o");
    lib_distortion.Export<&sceHmdDistortionInitialize>("ao8NZ+FRYJE");
    lib_distortion.Export<&sceHmdDistortionSetOutputMinColor>("8A4T5ahi790");
    lib_distortion.Export<&Func_B26430EA74FC3DC0>("smQw6nT8PcA");

    auto& lib = module.AddLibrary("libSceHmd", 1, "libSceHmd");
    lib.Export<&sceHmdDistortionGet2dVrCommand>("za4xJfzCBcM");
    lib.Export<&sceHmdDistortionGetCorrectionCommand>("grCYks4m8Jw");
    lib.Export<&sceHmdDistortionGetWideNearCorrectionCommand>("goi5ASvH-V8");
    lib.Export<&sceHmdDistortionGetWorkMemoryAlign>("8Ick-e6cDVY");
    lib.Export<&sceHmdDistortionGetWorkMemorySize>("D5JfdpJKvXk");
    lib.Export<&sceHmdGetDistortionParams>("mP2ZcYmDg-o");
    lib.Export<&Func_B614F290B67FB59B>("thTykLZ-tZs");
}
} // namespace Libraries::Hmd