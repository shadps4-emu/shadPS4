// SPDX-FileCopyrightText: Copyright 2024-2027 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "common/logging.h"
#include "core/libraries/error_codes.h"
#include "core/libraries/hmd/hmd.h"
#include "core/libraries/hmd/hmd_error.h"
#include "core/libraries/libs.h"

namespace Libraries::Hmd {

s32 PS4_SYSV_ABI sceHmdReprojectionStartMultilayer() {
    LOG_ERROR(Lib_Hmd, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceHmdReprojectionAddDisplayBuffer() {
    LOG_ERROR(Lib_Hmd, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceHmdReprojectionClearUserEventEnd() {
    LOG_ERROR(Lib_Hmd, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceHmdReprojectionClearUserEventStart() {
    LOG_ERROR(Lib_Hmd, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceHmdReprojectionDebugGetLastInfo() {
    LOG_ERROR(Lib_Hmd, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceHmdReprojectionDebugGetLastInfoMultilayer() {
    LOG_ERROR(Lib_Hmd, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceHmdReprojectionFinalize() {
    LOG_ERROR(Lib_Hmd, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceHmdReprojectionFinalizeCapture() {
    LOG_ERROR(Lib_Hmd, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceHmdReprojectionInitialize() {
    LOG_ERROR(Lib_Hmd, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceHmdReprojectionInitializeCapture() {
    LOG_ERROR(Lib_Hmd, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceHmdReprojectionQueryGarlicBuffAlign() {
    return 0x100;
}

s32 PS4_SYSV_ABI sceHmdReprojectionQueryGarlicBuffSize() {
    return 0x100000;
}

s32 PS4_SYSV_ABI sceHmdReprojectionQueryOnionBuffAlign() {
    return 0x100;
}

s32 PS4_SYSV_ABI sceHmdReprojectionQueryOnionBuffSize() {
    return 0x810;
}

s32 PS4_SYSV_ABI sceHmdReprojectionSetCallback() {
    LOG_ERROR(Lib_Hmd, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceHmdReprojectionSetDisplayBuffers() {
    LOG_ERROR(Lib_Hmd, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceHmdReprojectionSetOutputMinColor() {
    LOG_ERROR(Lib_Hmd, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceHmdReprojectionSetUserEventEnd() {
    LOG_ERROR(Lib_Hmd, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceHmdReprojectionSetUserEventStart() {
    LOG_ERROR(Lib_Hmd, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceHmdReprojectionStart() {
    LOG_ERROR(Lib_Hmd, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceHmdReprojectionStart2dVr() {
    LOG_ERROR(Lib_Hmd, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceHmdReprojectionStartCapture() {
    LOG_ERROR(Lib_Hmd, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceHmdReprojectionStartLiveCapture() {
    LOG_ERROR(Lib_Hmd, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceHmdReprojectionStartMultilayer2() {
    LOG_ERROR(Lib_Hmd, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceHmdReprojectionStartWideNear() {
    LOG_ERROR(Lib_Hmd, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceHmdReprojectionStartWideNearWithOverlay() {
    LOG_ERROR(Lib_Hmd, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceHmdReprojectionStartWithOverlay() {
    LOG_ERROR(Lib_Hmd, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceHmdReprojectionStop() {
    LOG_ERROR(Lib_Hmd, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceHmdReprojectionStopCapture() {
    LOG_ERROR(Lib_Hmd, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceHmdReprojectionStopLiveCapture() {
    LOG_ERROR(Lib_Hmd, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceHmdReprojectionUnsetCallback() {
    LOG_ERROR(Lib_Hmd, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceHmdReprojectionUnsetDisplayBuffers() {
    LOG_ERROR(Lib_Hmd, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI Func_A31A0320D80EAD99() {
    LOG_ERROR(Lib_Hmd, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI Func_B9A6FA0735EC7E49() {
    LOG_ERROR(Lib_Hmd, "(STUBBED) called");
    return ORBIS_OK;
}

void RegisterReprojection(HleModuleDefinition& module) {
    auto& lib_reprojectionmultilayer =
        module.AddLibrary("libsceHmdReprojectionMultilayer", 1, "libSceHmd");
    lib_reprojectionmultilayer.Export<&sceHmdReprojectionStartMultilayer>("8gH1aLgty5I");

    auto& lib = module.AddLibrary("libSceHmd", 1, "libSceHmd");
    lib.Export<&sceHmdReprojectionAddDisplayBuffer>("NTIbBpSH9ik");
    lib.Export<&sceHmdReprojectionClearUserEventEnd>("94+Ggm38KCg");
    lib.Export<&sceHmdReprojectionClearUserEventStart>("mdyFbaJj66M");
    lib.Export<&sceHmdReprojectionDebugGetLastInfo>("MdV0akauNow");
    lib.Export<&sceHmdReprojectionDebugGetLastInfoMultilayer>("ymiwVjPB5+k");
    lib.Export<&sceHmdReprojectionFinalize>("ZrV5YIqD09I");
    lib.Export<&sceHmdReprojectionFinalizeCapture>("utHD2Ab-Ixo");
    lib.Export<&sceHmdReprojectionInitialize>("OuygGEWkins");
    lib.Export<&sceHmdReprojectionInitializeCapture>("BTrQnC6fcAk");
    lib.Export<&sceHmdReprojectionQueryGarlicBuffAlign>("TkcANcGM0s8");
    lib.Export<&sceHmdReprojectionQueryGarlicBuffSize>("z0KtN1vqF2E");
    lib.Export<&sceHmdReprojectionQueryOnionBuffAlign>("IWybWbR-xvA");
    lib.Export<&sceHmdReprojectionQueryOnionBuffSize>("kLUAkN6a1e8");
    lib.Export<&sceHmdReprojectionSetCallback>("6CRWGc-evO4");
    lib.Export<&sceHmdReprojectionSetDisplayBuffers>("E+dPfjeQLHI");
    lib.Export<&sceHmdReprojectionSetOutputMinColor>("LjdLRysHU6Y");
    lib.Export<&sceHmdReprojectionSetUserEventEnd>("knyIhlkpLgE");
    lib.Export<&sceHmdReprojectionSetUserEventStart>("7as0CjXW1B8");
    lib.Export<&sceHmdReprojectionStart>("dntZTJ7meIU");
    lib.Export<&sceHmdReprojectionStart2dVr>("q3e8+nEguyE");
    lib.Export<&sceHmdReprojectionStartCapture>("RrvyU1pjb9A");
    lib.Export<&sceHmdReprojectionStartLiveCapture>("XZ5QUzb4ae0");
    lib.Export<&sceHmdReprojectionStartMultilayer>("8gH1aLgty5I");
    lib.Export<&sceHmdReprojectionStartMultilayer2>("gqAG7JYeE7A");
    lib.Export<&sceHmdReprojectionStartWideNear>("3JyuejcNhC0");
    lib.Export<&sceHmdReprojectionStartWideNearWithOverlay>("mKa8scOc4-k");
    lib.Export<&sceHmdReprojectionStartWithOverlay>("kcldQ7zLYQQ");
    lib.Export<&sceHmdReprojectionStop>("vzMEkwBQciM");
    lib.Export<&sceHmdReprojectionStopCapture>("F7Sndm5teWw");
    lib.Export<&sceHmdReprojectionStopLiveCapture>("PAa6cUL5bR4");
    lib.Export<&sceHmdReprojectionUnsetCallback>("0wnZViigP9o");
    lib.Export<&sceHmdReprojectionUnsetDisplayBuffers>("iGNNpDDjcwo");
    lib.Export<&Func_A31A0320D80EAD99>("oxoDINgOrZk");
    lib.Export<&Func_B9A6FA0735EC7E49>("uab6BzXsfkk");
}
} // namespace Libraries::Hmd