// SPDX-FileCopyrightText: Copyright 2026-2027 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "common/logging.h"
#include "core/libraries/error_codes.h"
#include "core/libraries/hmd/vrservicedialog.h"
#include "core/libraries/libs.h"

namespace Libraries::VrServiceDialog {

s32 PS4_SYSV_ABI sceVrServiceDialogClose() {
    LOG_ERROR(Lib_VrServiceDialog, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceVrServiceDialogGetResult() {
    LOG_ERROR(Lib_VrServiceDialog, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceVrServiceDialogGetStatus() {
    LOG_ERROR(Lib_VrServiceDialog, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceVrServiceDialogInitialize() {
    LOG_ERROR(Lib_VrServiceDialog, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceVrServiceDialogOpen() {
    LOG_ERROR(Lib_VrServiceDialog, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceVrServiceDialogTerminate() {
    LOG_ERROR(Lib_VrServiceDialog, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceVrServiceDialogUpdateStatus() {
    LOG_ERROR(Lib_VrServiceDialog, "(STUBBED) called");
    return 3; // finished
}

void RegisterLib(HleModuleDefinition& module) {
    auto& lib = module.AddLibrary("libSceVrServiceDialog", 1, "libSceVrServiceDialog");
    lib.Export<&sceVrServiceDialogClose>("hBH2ABP7IeY");
    lib.Export<&sceVrServiceDialogGetResult>("cYnBkgm8I0c");
    lib.Export<&sceVrServiceDialogGetStatus>("kUavKmsczkY");
    lib.Export<&sceVrServiceDialogInitialize>("hYFXG8FWThI");
    lib.Export<&sceVrServiceDialogOpen>("60-cjn5Dn0Q");
    lib.Export<&sceVrServiceDialogTerminate>("M4xKWUytNMo");
    lib.Export<&sceVrServiceDialogUpdateStatus>("RmRtBJpoHlA");
};

} // namespace Libraries::VrServiceDialog