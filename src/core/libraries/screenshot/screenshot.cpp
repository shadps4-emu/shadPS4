// SPDX-FileCopyrightText: Copyright 2024-2027 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "common/logging.h"
#include "core/libraries/error_codes.h"
#include "core/libraries/libs.h"
#include "screenshot.h"

namespace Libraries::ScreenShot {

int PS4_SYSV_ABI _Z5dummyv() {
    LOG_ERROR(Lib_Screenshot, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceScreenShotCapture() {
    LOG_ERROR(Lib_Screenshot, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceScreenShotDisable() {
    LOG_ERROR(Lib_Screenshot, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceScreenShotDisableNotification() {
    LOG_ERROR(Lib_Screenshot, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceScreenShotEnable() {
    LOG_ERROR(Lib_Screenshot, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceScreenShotEnableNotification() {
    LOG_ERROR(Lib_Screenshot, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceScreenShotGetAppInfo() {
    LOG_ERROR(Lib_Screenshot, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceScreenShotGetDrcParam() {
    LOG_ERROR(Lib_Screenshot, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceScreenShotIsDisabled() {
    LOG_ERROR(Lib_Screenshot, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceScreenShotIsVshScreenCaptureDisabled() {
    LOG_ERROR(Lib_Screenshot, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceScreenShotSetOverlayImage() {
    LOG_ERROR(Lib_Screenshot, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceScreenShotSetOverlayImageWithOrigin() {
    LOG_ERROR(Lib_Screenshot, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceScreenShotSetParam() {
    LOG_ERROR(Lib_Screenshot, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceScreenShotSetDrcParam() {
    LOG_ERROR(Lib_Screenshot, "(STUBBED) called");
    return ORBIS_OK;
}

void RegisterLib(HleModuleDefinition& module) {
    auto& lib = module.AddLibrary("libSceScreenShot", 1, "libSceScreenShot");
    lib.Export<&_Z5dummyv>("AS45QoYHjc4");
    lib.Export<&sceScreenShotCapture>("JuMLLmmvRgk");
    lib.Export<&sceScreenShotDisable>("tIYf0W5VTi8");
    lib.Export<&sceScreenShotDisableNotification>("ysfza71rm9M");
    lib.Export<&sceScreenShotEnable>("2xxUtuC-RzE");
    lib.Export<&sceScreenShotEnableNotification>("BDUaqlVdSAY");
    lib.Export<&sceScreenShotGetAppInfo>("hNmK4SdhPT0");
    lib.Export<&sceScreenShotGetDrcParam>("VlAQIgXa2R0");
    lib.Export<&sceScreenShotIsDisabled>("-SV-oTNGFQk");
    lib.Export<&sceScreenShotIsVshScreenCaptureDisabled>("ICNJ-1POs84");
    lib.Export<&sceScreenShotSetOverlayImage>("ahHhOf+QNkQ");
    lib.Export<&sceScreenShotSetOverlayImageWithOrigin>("73WQ4Jj0nJI");
    lib.Export<&sceScreenShotSetParam>("G7KlmIYFIZc");

    auto& lib_drc = module.AddLibrary("libSceScreenShotDrc", 1, "libSceScreenShot");
    lib_drc.Export<&sceScreenShotSetDrcParam>("itlWFWV3Tzc");
}

} // namespace Libraries::ScreenShot