// SPDX-FileCopyrightText: Copyright 2024-2027 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "common/logging.h"
#include "core/libraries/error_codes.h"
#include "core/libraries/libs.h"
#include "core/libraries/ngs2/ngs2.h"
#include "core/libraries/ngs2/ngs2_custom.h"
#include "core/libraries/ngs2/ngs2_error.h"
#include "core/libraries/ngs2/ngs2_geom.h"
#include "core/libraries/ngs2/ngs2_impl.h"
#include "core/libraries/ngs2/ngs2_pan.h"
#include "core/libraries/ngs2/ngs2_report.h"

namespace Libraries::Ngs2 {

// Ngs2

s32 PS4_SYSV_ABI sceNgs2CalcWaveformBlock(const OrbisNgs2WaveformFormat* format, u32 samplePos,
                                          u32 numSamples, OrbisNgs2WaveformBlock* outBlock) {
    LOG_ERROR(Lib_Ngs2, "samplePos = {}, numSamples = {}", samplePos, numSamples);
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNgs2GetWaveformFrameInfo(const OrbisNgs2WaveformFormat* format,
                                             u32* outFrameSize, u32* outNumFrameSamples,
                                             u32* outUnitsPerFrame, u32* outNumDelaySamples) {
    LOG_ERROR(Lib_Ngs2, "called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNgs2ParseWaveformData(const void* data, size_t dataSize,
                                          OrbisNgs2WaveformInfo* outInfo) {
    LOG_ERROR(Lib_Ngs2, "dataSize = {}", dataSize);
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNgs2ParseWaveformFile(const char* path, u64 offset,
                                          OrbisNgs2WaveformInfo* outInfo) {
    LOG_ERROR(Lib_Ngs2, "path = {}, offset = {}", path, offset);
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNgs2ParseWaveformUser(OrbisNgs2ParseReadHandler handler, uintptr_t userData,
                                          OrbisNgs2WaveformInfo* outInfo) {
    LOG_ERROR(Lib_Ngs2, "userData = {}", userData);
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNgs2RackCreate(OrbisNgs2Handle systemHandle, u32 rackId,
                                   const OrbisNgs2RackOption* option,
                                   const OrbisNgs2ContextBufferInfo* bufferInfo,
                                   OrbisNgs2Handle* outHandle) {
    return Impl::RackCreate(systemHandle, rackId, option, bufferInfo, outHandle);
}

s32 PS4_SYSV_ABI sceNgs2RackCreateWithAllocator(OrbisNgs2Handle systemHandle, u32 rackId,
                                                const OrbisNgs2RackOption* option,
                                                const OrbisNgs2BufferAllocator* allocator,
                                                OrbisNgs2Handle* outHandle) {
    return Impl::RackCreateWithAllocator(systemHandle, rackId, option, allocator, outHandle);
}

s32 PS4_SYSV_ABI sceNgs2RackDestroy(OrbisNgs2Handle rackHandle,
                                    OrbisNgs2ContextBufferInfo* outBufferInfo) {
    return Impl::RackDestroy(rackHandle, outBufferInfo);
}

s32 PS4_SYSV_ABI sceNgs2RackGetInfo(OrbisNgs2Handle rackHandle, OrbisNgs2RackInfo* outInfo,
                                    size_t infoSize) {
    return Impl::RackGetInfo(rackHandle, outInfo, infoSize);
}

s32 PS4_SYSV_ABI sceNgs2RackGetUserData(OrbisNgs2Handle rackHandle, uintptr_t* outUserData) {
    return Impl::RackGetUserData(rackHandle, outUserData);
}

s32 PS4_SYSV_ABI sceNgs2RackGetVoiceHandle(OrbisNgs2Handle rackHandle, u32 voiceIndex,
                                           OrbisNgs2Handle* outHandle) {
    return Impl::RackGetVoiceHandle(rackHandle, voiceIndex, outHandle);
}

s32 PS4_SYSV_ABI sceNgs2RackLock(OrbisNgs2Handle rackHandle) {
    LOG_ERROR(Lib_Ngs2, "called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNgs2RackQueryBufferSize(u32 rackId, const OrbisNgs2RackOption* option,
                                            OrbisNgs2ContextBufferInfo* outBufferInfo) {
    return Impl::RackQueryBufferSize(rackId, option, outBufferInfo);
}

s32 PS4_SYSV_ABI sceNgs2RackSetUserData(OrbisNgs2Handle rackHandle, uintptr_t userData) {
    return Impl::RackSetUserData(rackHandle, userData);
}

s32 PS4_SYSV_ABI sceNgs2RackUnlock(OrbisNgs2Handle rackHandle) {
    LOG_ERROR(Lib_Ngs2, "called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNgs2SystemCreate(const OrbisNgs2SystemOption* option,
                                     const OrbisNgs2ContextBufferInfo* bufferInfo,
                                     OrbisNgs2Handle* outHandle) {
    return Impl::SystemCreate(option, bufferInfo, outHandle);
}

s32 PS4_SYSV_ABI sceNgs2SystemCreateWithAllocator(const OrbisNgs2SystemOption* option,
                                                  const OrbisNgs2BufferAllocator* allocator,
                                                  OrbisNgs2Handle* outHandle) {
    return Impl::SystemCreateWithAllocator(option, allocator, outHandle);
}

s32 PS4_SYSV_ABI sceNgs2SystemDestroy(OrbisNgs2Handle systemHandle,
                                      OrbisNgs2ContextBufferInfo* outBufferInfo) {
    return Impl::SystemDestroy(systemHandle, outBufferInfo);
}

s32 PS4_SYSV_ABI sceNgs2SystemEnumHandles(OrbisNgs2Handle* aOutHandle, u32 maxHandles) {
    return Impl::SystemEnumHandles(aOutHandle, maxHandles);
}

s32 PS4_SYSV_ABI sceNgs2SystemEnumRackHandles(OrbisNgs2Handle systemHandle,
                                              OrbisNgs2Handle* aOutHandle, u32 maxHandles) {
    return Impl::SystemEnumRackHandles(systemHandle, aOutHandle, maxHandles);
}

s32 PS4_SYSV_ABI sceNgs2SystemGetInfo(OrbisNgs2Handle rackHandle, OrbisNgs2SystemInfo* outInfo,
                                      size_t infoSize) {
    return Impl::SystemGetInfo(rackHandle, outInfo, infoSize);
}

s32 PS4_SYSV_ABI sceNgs2SystemGetUserData(OrbisNgs2Handle systemHandle, uintptr_t* outUserData) {
    return Impl::SystemGetUserData(systemHandle, outUserData);
}

s32 PS4_SYSV_ABI sceNgs2SystemLock(OrbisNgs2Handle systemHandle) {
    if (!systemHandle) {
        LOG_ERROR(Lib_Ngs2, "systemHandle is nullptr");
        return ORBIS_NGS2_ERROR_INVALID_SYSTEM_HANDLE;
    }
    LOG_ERROR(Lib_Ngs2, "called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNgs2SystemQueryBufferSize(const OrbisNgs2SystemOption* option,
                                              OrbisNgs2ContextBufferInfo* outBufferInfo) {
    return Impl::SystemQueryBufferSize(option, outBufferInfo);
}

s32 PS4_SYSV_ABI sceNgs2SystemRender(OrbisNgs2Handle systemHandle,
                                     const OrbisNgs2RenderBufferInfo* aBufferInfo,
                                     u32 numBufferInfo) {
    return Impl::SystemRender(systemHandle, aBufferInfo, numBufferInfo);
}

static s32 PS4_SYSV_ABI sceNgs2SystemResetOption(OrbisNgs2SystemOption* outOption) {
    static const OrbisNgs2SystemOption option = {
        sizeof(OrbisNgs2SystemOption), "", 0, 512, 256, 48000, {0}};

    if (!outOption) {
        LOG_ERROR(Lib_Ngs2, "Invalid system option address {}", (void*)outOption);
        return ORBIS_NGS2_ERROR_INVALID_OPTION_ADDRESS;
    }
    *outOption = option;

    LOG_INFO(Lib_Ngs2, "called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNgs2SystemSetGrainSamples(OrbisNgs2Handle systemHandle, u32 numSamples) {
    return Impl::SystemSetGrainSamples(systemHandle, numSamples);
}

s32 PS4_SYSV_ABI sceNgs2SystemSetSampleRate(OrbisNgs2Handle systemHandle, u32 sampleRate) {
    return Impl::SystemSetSampleRate(systemHandle, sampleRate);
}

s32 PS4_SYSV_ABI sceNgs2SystemSetUserData(OrbisNgs2Handle systemHandle, uintptr_t userData) {
    return Impl::SystemSetUserData(systemHandle, userData);
}

s32 PS4_SYSV_ABI sceNgs2SystemUnlock(OrbisNgs2Handle systemHandle) {
    if (!systemHandle) {
        LOG_ERROR(Lib_Ngs2, "systemHandle is nullptr");
        return ORBIS_NGS2_ERROR_INVALID_SYSTEM_HANDLE;
    }
    LOG_ERROR(Lib_Ngs2, "called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNgs2VoiceControl(OrbisNgs2Handle voiceHandle,
                                     const OrbisNgs2VoiceParamHeader* paramList) {
    return Impl::VoiceControl(voiceHandle, paramList);
}

s32 PS4_SYSV_ABI sceNgs2VoiceGetMatrixInfo(OrbisNgs2Handle voiceHandle, u32 matrixId,
                                           OrbisNgs2VoiceMatrixInfo* outInfo, size_t outInfoSize) {
    LOG_ERROR(Lib_Ngs2, "matrixId = {}, outInfoSize = {}", matrixId, outInfoSize);
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNgs2VoiceGetOwner(OrbisNgs2Handle voiceHandle, OrbisNgs2Handle* outRackHandle,
                                      u32* outVoiceId) {
    return Impl::VoiceGetOwner(voiceHandle, outRackHandle, outVoiceId);
}

s32 PS4_SYSV_ABI sceNgs2VoiceGetPortInfo(OrbisNgs2Handle voiceHandle, u32 port,
                                         OrbisNgs2VoicePortInfo* outInfo, size_t outInfoSize) {
    LOG_ERROR(Lib_Ngs2, "port = {}, outInfoSize = {}", port, outInfoSize);
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNgs2VoiceGetState(OrbisNgs2Handle voiceHandle, OrbisNgs2VoiceState* outState,
                                      size_t stateSize) {
    return Impl::VoiceGetState(voiceHandle, outState, stateSize);
}

s32 PS4_SYSV_ABI sceNgs2VoiceGetStateFlags(OrbisNgs2Handle voiceHandle, u32* outStateFlags) {
    return Impl::VoiceGetStateFlags(voiceHandle, outStateFlags);
}

// Ngs2Custom

s32 PS4_SYSV_ABI sceNgs2CustomRackGetModuleInfo(OrbisNgs2Handle rackHandle, u32 moduleIndex,
                                                OrbisNgs2CustomModuleInfo* outInfo,
                                                size_t infoSize) {
    LOG_ERROR(Lib_Ngs2, "moduleIndex = {}, infoSize = {}", moduleIndex, infoSize);
    return ORBIS_OK;
}

// Ngs2Geom

s32 PS4_SYSV_ABI sceNgs2GeomResetListenerParam(OrbisNgs2GeomListenerParam* outListenerParam) {
    LOG_ERROR(Lib_Ngs2, "called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNgs2GeomResetSourceParam(OrbisNgs2GeomSourceParam* outSourceParam) {
    LOG_ERROR(Lib_Ngs2, "called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNgs2GeomCalcListener(const OrbisNgs2GeomListenerParam* param,
                                         OrbisNgs2GeomListenerWork* outWork, u32 flags) {
    LOG_ERROR(Lib_Ngs2, "flags = {}", flags);
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNgs2GeomApply(const OrbisNgs2GeomListenerWork* listener,
                                  const OrbisNgs2GeomSourceParam* source,
                                  OrbisNgs2GeomAttribute* outAttrib, u32 flags) {
    LOG_ERROR(Lib_Ngs2, "flags = {}", flags);
    return ORBIS_OK;
}

// Ngs2Pan

s32 PS4_SYSV_ABI sceNgs2PanInit(OrbisNgs2PanWork* work, const float* aSpeakerAngle, float unitAngle,
                                u32 numSpeakers) {
    LOG_ERROR(Lib_Ngs2, "unitAngle = {}, numSpeakers = {}", unitAngle, numSpeakers);
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNgs2PanGetVolumeMatrix(OrbisNgs2PanWork* work, const OrbisNgs2PanParam* aParam,
                                           u32 numParams, u32 matrixFormat,
                                           float* outVolumeMatrix) {
    LOG_ERROR(Lib_Ngs2, "numParams = {}, matrixFormat = {}", numParams, matrixFormat);
    return ORBIS_OK;
}

// Ngs2Report

s32 PS4_SYSV_ABI sceNgs2ReportRegisterHandler(u32 reportType, OrbisNgs2ReportHandler handler,
                                              uintptr_t userData, OrbisNgs2Handle* outHandle) {
    LOG_INFO(Lib_Ngs2, "reportType = {}, userData = {}", reportType, userData);
    if (!handler) {
        LOG_ERROR(Lib_Ngs2, "handler is nullptr");
        return ORBIS_NGS2_ERROR_INVALID_REPORT_HANDLE;
    }
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNgs2ReportUnregisterHandler(OrbisNgs2Handle reportHandle) {
    if (!reportHandle) {
        LOG_ERROR(Lib_Ngs2, "reportHandle is nullptr");
        return ORBIS_NGS2_ERROR_INVALID_REPORT_HANDLE;
    }
    LOG_INFO(Lib_Ngs2, "called");
    return ORBIS_OK;
}

// Unknown

int PS4_SYSV_ABI sceNgs2FftInit() {
    LOG_ERROR(Lib_Ngs2, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceNgs2FftProcess() {
    LOG_ERROR(Lib_Ngs2, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceNgs2FftQuerySize() {
    LOG_ERROR(Lib_Ngs2, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceNgs2JobSchedulerResetOption() {
    LOG_ERROR(Lib_Ngs2, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceNgs2ModuleArrayEnumItems() {
    LOG_ERROR(Lib_Ngs2, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceNgs2ModuleEnumConfigs() {
    LOG_ERROR(Lib_Ngs2, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceNgs2ModuleQueueEnumItems() {
    LOG_ERROR(Lib_Ngs2, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceNgs2RackQueryInfo() {
    LOG_ERROR(Lib_Ngs2, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceNgs2RackRunCommands() {
    LOG_ERROR(Lib_Ngs2, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceNgs2SystemQueryInfo() {
    LOG_ERROR(Lib_Ngs2, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceNgs2SystemRunCommands() {
    LOG_ERROR(Lib_Ngs2, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceNgs2SystemSetLoudThreshold() {
    LOG_ERROR(Lib_Ngs2, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceNgs2StreamCreate() {
    LOG_ERROR(Lib_Ngs2, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceNgs2StreamCreateWithAllocator() {
    LOG_ERROR(Lib_Ngs2, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceNgs2StreamDestroy() {
    LOG_ERROR(Lib_Ngs2, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceNgs2StreamQueryBufferSize() {
    LOG_ERROR(Lib_Ngs2, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceNgs2StreamQueryInfo() {
    LOG_ERROR(Lib_Ngs2, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceNgs2StreamResetOption() {
    LOG_ERROR(Lib_Ngs2, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceNgs2StreamRunCommands() {
    LOG_ERROR(Lib_Ngs2, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceNgs2VoiceQueryInfo() {
    LOG_ERROR(Lib_Ngs2, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceNgs2VoiceRunCommands() {
    LOG_ERROR(Lib_Ngs2, "(STUBBED) called");
    return ORBIS_OK;
}

void RegisterLib(HleModuleDefinition& module) {
    auto& lib = module.AddLibrary("libSceNgs2", 1, "libSceNgs2");
    lib.Export<&sceNgs2CalcWaveformBlock>("3pCNbVM11UA");
    lib.Export<&sceNgs2CustomRackGetModuleInfo>("6qN1zaEZuN0");
    lib.Export<&sceNgs2FftInit>("Kg1MA5j7KFk");
    lib.Export<&sceNgs2FftProcess>("D8eCqBxSojA");
    lib.Export<&sceNgs2FftQuerySize>("-YNfTO6KOMY");
    lib.Export<&sceNgs2GeomApply>("eF8yRCC6W64");
    lib.Export<&sceNgs2GeomCalcListener>("1WsleK-MTkE");
    lib.Export<&sceNgs2GeomResetListenerParam>("7Lcfo8SmpsU");
    lib.Export<&sceNgs2GeomResetSourceParam>("0lbbayqDNoE");
    lib.Export<&sceNgs2GetWaveformFrameInfo>("ekGJmmoc8j4");
    lib.Export<&sceNgs2JobSchedulerResetOption>("BcoPfWfpvVI");
    lib.Export<&sceNgs2ModuleArrayEnumItems>("EEemGEQCjO8");
    lib.Export<&sceNgs2ModuleEnumConfigs>("TaoNtmMKkXQ");
    lib.Export<&sceNgs2ModuleQueueEnumItems>("ve6bZi+1sYQ");
    lib.Export<&sceNgs2PanGetVolumeMatrix>("gbMKV+8Enuo");
    lib.Export<&sceNgs2PanInit>("xa8oL9dmXkM");
    lib.Export<&sceNgs2ParseWaveformData>("hyVLT2VlOYk");
    lib.Export<&sceNgs2ParseWaveformFile>("iprCTXPVWMI");
    lib.Export<&sceNgs2ParseWaveformUser>("t9T0QM17Kvo");
    lib.Export<&sceNgs2RackCreate>("cLV4aiT9JpA");
    lib.Export<&sceNgs2RackCreateWithAllocator>("U546k6orxQo");
    lib.Export<&sceNgs2RackDestroy>("lCqD7oycmIM");
    lib.Export<&sceNgs2RackGetInfo>("M4LYATRhRUE");
    lib.Export<&sceNgs2RackGetUserData>("Mn4XNDg03XY");
    lib.Export<&sceNgs2RackGetVoiceHandle>("MwmHz8pAdAo");
    lib.Export<&sceNgs2RackLock>("MzTa7VLjogY");
    lib.Export<&sceNgs2RackQueryBufferSize>("0eFLVCfWVds");
    lib.Export<&sceNgs2RackQueryInfo>("TZqb8E-j3dY");
    lib.Export<&sceNgs2RackRunCommands>("MI2VmBx2RbM");
    lib.Export<&sceNgs2RackSetUserData>("JNTMIaBIbV4");
    lib.Export<&sceNgs2RackUnlock>("++YZ7P9e87U");
    lib.Export<&sceNgs2ReportRegisterHandler>("uBIN24Tv2MI");
    lib.Export<&sceNgs2ReportUnregisterHandler>("nPzb7Ly-VjE");
    lib.Export<&sceNgs2SystemCreate>("koBbCMvOKWw");
    lib.Export<&sceNgs2SystemCreateWithAllocator>("mPYgU4oYpuY");
    lib.Export<&sceNgs2SystemDestroy>("u-WrYDaJA3k");
    lib.Export<&sceNgs2SystemEnumHandles>("vubFP0T6MP0");
    lib.Export<&sceNgs2SystemEnumRackHandles>("U-+7HsswcIs");
    lib.Export<&sceNgs2SystemGetInfo>("vU7TQ62pItw");
    lib.Export<&sceNgs2SystemGetUserData>("4lFaRxd-aLs");
    lib.Export<&sceNgs2SystemLock>("gThZqM5PYlQ");
    lib.Export<&sceNgs2SystemQueryBufferSize>("pgFAiLR5qT4");
    lib.Export<&sceNgs2SystemQueryInfo>("3oIK7y7O4k0");
    lib.Export<&sceNgs2SystemRender>("i0VnXM-C9fc");
    lib.Export<&sceNgs2SystemResetOption>("AQkj7C0f3PY");
    lib.Export<&sceNgs2SystemRunCommands>("gXiormHoZZ4");
    lib.Export<&sceNgs2SystemSetGrainSamples>("l4Q2dWEH6UM");
    lib.Export<&sceNgs2SystemSetLoudThreshold>("Wdlx0ZFTV9s");
    lib.Export<&sceNgs2SystemSetSampleRate>("-tbc2SxQD60");
    lib.Export<&sceNgs2SystemSetUserData>("GZB2v0XnG0k");
    lib.Export<&sceNgs2SystemUnlock>("JXRC5n0RQls");
    lib.Export<&sceNgs2StreamCreate>("sU2St3agdjg");
    lib.Export<&sceNgs2StreamCreateWithAllocator>("I+RLwaauggA");
    lib.Export<&sceNgs2StreamDestroy>("bfoMXnTRtwE");
    lib.Export<&sceNgs2StreamQueryBufferSize>("dxulc33msHM");
    lib.Export<&sceNgs2StreamQueryInfo>("rfw6ufRsmow");
    lib.Export<&sceNgs2StreamResetOption>("q+2W8YdK0F8");
    lib.Export<&sceNgs2StreamRunCommands>("qQHCi9pjDps");
    lib.Export<&sceNgs2VoiceControl>("uu94irFOGpA");
    lib.Export<&sceNgs2VoiceGetMatrixInfo>("jjBVvPN9964");
    lib.Export<&sceNgs2VoiceGetOwner>("W-Z8wWMBnhk");
    lib.Export<&sceNgs2VoiceGetPortInfo>("WCayTgob7-o");
    lib.Export<&sceNgs2VoiceGetState>("-TOuuAQ-buE");
    lib.Export<&sceNgs2VoiceGetStateFlags>("rEh728kXk3w");

    lib.Export<&sceNgs2VoiceQueryInfo>("9eic4AmjGVI");
    lib.Export<&sceNgs2VoiceRunCommands>("AbYvTOZ8Pts");
}

} // namespace Libraries::Ngs2
