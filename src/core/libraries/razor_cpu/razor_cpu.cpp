// SPDX-FileCopyrightText: Copyright 2024-2027 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "razor_cpu.h"

#include "common/logging.h"
#include "core/libraries/error_codes.h"
#include "core/libraries/libs.h"

namespace Libraries::RazorCpu {

s32 PS4_SYSV_ABI sceRazorCpuBeginLogicalFileAccess() {
    LOG_DEBUG(Lib_RazorCpu, "(STUBBED) called");
    return ORBIS_OK;
}

void PS4_SYSV_ABI sceRazorCpuDisableFiberUserMarkers() {
    LOG_DEBUG(Lib_RazorCpu, "(STUBBED) called");
}

s32 PS4_SYSV_ABI sceRazorCpuEndLogicalFileAccess() {
    LOG_DEBUG(Lib_RazorCpu, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceRazorCpuFiberLogNameChange() {
    LOG_DEBUG(Lib_RazorCpu, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceRazorCpuFiberSwitch() {
    LOG_DEBUG(Lib_RazorCpu, "(STUBBED) called");
    return ORBIS_OK;
}

bool PS4_SYSV_ABI sceRazorCpuFlushOccurred() {
    LOG_DEBUG(Lib_RazorCpu, "(STUBBED) called");
    return false;
}

s32 PS4_SYSV_ABI sceRazorCpuGetDataTagStorageSize() {
    LOG_DEBUG(Lib_RazorCpu, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceRazorCpuGpuMarkerSync() {
    LOG_DEBUG(Lib_RazorCpu, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceRazorCpuInitDataTags() {
    LOG_DEBUG(Lib_RazorCpu, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceRazorCpuInitializeGpuMarkerContext() {
    LOG_DEBUG(Lib_RazorCpu, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceRazorCpuInitializeInternal() {
    LOG_DEBUG(Lib_RazorCpu, "(STUBBED) called");
    return ORBIS_OK;
}

bool PS4_SYSV_ABI sceRazorCpuIsCapturing() {
    LOG_DEBUG(Lib_RazorCpu, "(STUBBED) called");
    return false;
}

s32 PS4_SYSV_ABI sceRazorCpuJobManagerDispatch() {
    LOG_DEBUG(Lib_RazorCpu, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceRazorCpuJobManagerJob() {
    LOG_DEBUG(Lib_RazorCpu, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceRazorCpuJobManagerSequence() {
    LOG_DEBUG(Lib_RazorCpu, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceRazorCpuNamedSync() {
    LOG_DEBUG(Lib_RazorCpu, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceRazorCpuPlotValue() {
    LOG_DEBUG(Lib_RazorCpu, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceRazorCpuPopMarker() {
    LOG_DEBUG(Lib_RazorCpu, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceRazorCpuPushMarker() {
    LOG_DEBUG(Lib_RazorCpu, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceRazorCpuPushMarkerStatic() {
    LOG_DEBUG(Lib_RazorCpu, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceRazorCpuResizeTaggedBuffer() {
    LOG_DEBUG(Lib_RazorCpu, "(STUBBED) called");
    return ORBIS_OK;
}

void PS4_SYSV_ABI sceRazorCpuSetPopMarkerCallback() {
    LOG_DEBUG(Lib_RazorCpu, "(STUBBED) called");
}

void PS4_SYSV_ABI sceRazorCpuSetPushMarkerCallback() {
    LOG_DEBUG(Lib_RazorCpu, "(STUBBED) called");
}

void PS4_SYSV_ABI sceRazorCpuSetPushMarkerStaticCallback() {
    LOG_DEBUG(Lib_RazorCpu, "(STUBBED) called");
}

s32 PS4_SYSV_ABI sceRazorCpuShutdownDataTags() {
    LOG_DEBUG(Lib_RazorCpu, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceRazorCpuStartCaptureInternal() {
    LOG_DEBUG(Lib_RazorCpu, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceRazorCpuStopCaptureInternal() {
    LOG_DEBUG(Lib_RazorCpu, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceRazorCpuSync() {
    LOG_DEBUG(Lib_RazorCpu, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceRazorCpuTagArray() {
    LOG_DEBUG(Lib_RazorCpu, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceRazorCpuTagBuffer() {
    LOG_DEBUG(Lib_RazorCpu, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceRazorCpuUnTagBuffer() {
    LOG_DEBUG(Lib_RazorCpu, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceRazorCpuWorkloadRunBegin() {
    LOG_DEBUG(Lib_RazorCpu, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceRazorCpuWorkloadRunEnd() {
    LOG_DEBUG(Lib_RazorCpu, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceRazorCpuWorkloadSubmit() {
    LOG_DEBUG(Lib_RazorCpu, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceRazorCpuWriteBookmark() {
    LOG_DEBUG(Lib_RazorCpu, "(STUBBED) called");
    return ORBIS_OK;
}

void RegisterLib(HleModuleDefinition& module) {
    auto& lib = module.AddLibrary("libSceRazorCpu", 1, "libSceRazorCpu");
    lib.Export<&sceRazorCpuBeginLogicalFileAccess>("JFzLJBlYIJE");
    lib.Export<&sceRazorCpuDisableFiberUserMarkers>("SfRTRZ1Sh+U");
    lib.Export<&sceRazorCpuEndLogicalFileAccess>("gVioM9cbiDs");
    lib.Export<&sceRazorCpuFiberLogNameChange>("G90IIOtgFQ0");
    lib.Export<&sceRazorCpuFiberSwitch>("PAytDtFGpqY");
    lib.Export<&sceRazorCpuFlushOccurred>("sPhrQD31ClM");
    lib.Export<&sceRazorCpuGetDataTagStorageSize>("B782NptkGUc");
    lib.Export<&sceRazorCpuGpuMarkerSync>("EH9Au2RlSrE");
    lib.Export<&sceRazorCpuInitDataTags>("A7oRMdaOJP8");
    lib.Export<&sceRazorCpuInitializeGpuMarkerContext>("NFwh-J-BrI0");
    lib.Export<&sceRazorCpuInitializeInternal>("ElNyedXaa4o");
    lib.Export<&sceRazorCpuIsCapturing>("EboejOQvLL4");
    lib.Export<&sceRazorCpuJobManagerDispatch>("dnEdyY4+klQ");
    lib.Export<&sceRazorCpuJobManagerJob>("KP+TBWGHlgs");
    lib.Export<&sceRazorCpuJobManagerSequence>("9FowWFMEIM8");
    lib.Export<&sceRazorCpuNamedSync>("XCuZoBSVFG8");
    lib.Export<&sceRazorCpuPlotValue>("njGikRrxkC0");
    lib.Export<&sceRazorCpuPopMarker>("YpkGsMXP3ew");
    lib.Export<&sceRazorCpuPushMarker>("zw+celG7zSI");
    lib.Export<&sceRazorCpuPushMarkerStatic>("uZrOwuNJX-M");
    lib.Export<&sceRazorCpuResizeTaggedBuffer>("D0yUjM33QqU");
    lib.Export<&sceRazorCpuSetPopMarkerCallback>("jqYWaTfgZs0");
    lib.Export<&sceRazorCpuSetPushMarkerCallback>("DJsHcEb94n0");
    lib.Export<&sceRazorCpuSetPushMarkerStaticCallback>("EZtqozPTS4M");
    lib.Export<&sceRazorCpuShutdownDataTags>("emklx7RK-LY");
    lib.Export<&sceRazorCpuStartCaptureInternal>("TIytAjYeaik");
    lib.Export<&sceRazorCpuStopCaptureInternal>("jWpkVWdMrsM");
    lib.Export<&sceRazorCpuSync>("Ax7NjOzctIM");
    lib.Export<&sceRazorCpuTagArray>("we3oTKSPSTw");
    lib.Export<&sceRazorCpuTagBuffer>("vyjdThnQfQQ");
    lib.Export<&sceRazorCpuUnTagBuffer>("0yNHPIkVTmw");
    lib.Export<&sceRazorCpuWorkloadRunBegin>("Crha9LvwvJM");
    lib.Export<&sceRazorCpuWorkloadRunEnd>("q1GxBfGHO0s");
    lib.Export<&sceRazorCpuWorkloadSubmit>("6rUvx-6QmYc");
    lib.Export<&sceRazorCpuWriteBookmark>("G3brhegfyNg");
}

} // namespace Libraries::RazorCpu