// SPDX-FileCopyrightText: Copyright 2025-2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "common/elf_info.h"
#include "common/logging/log.h"
#include "core/emulator_settings.h"
#include "core/kernel/kernel.h"
#include "core/libraries/camera/camera.h"
#include "core/libraries/camera/camera_helpers.h"
#include "core/libraries/error_codes.h"
#include "core/libraries/kernel/memory.h"
#include "core/libraries/kernel/process.h"
#include "core/libraries/libs.h"

#include <utility>

#include <thread>
#include "SDL3/SDL_camera.h"

namespace Libraries::Camera {

struct LibkernelImports {
    Symbol<&Kernel::sceKernelMapNamedSystemFlexibleMemory, "kc+LEEIYakc">
        sceKernelMapNamedSystemFlexibleMemory;
};

static const LibkernelImports* g_libkernel{};

bool g_library_opened = false;
s32 g_firmware_version = 0;

static s32 g_handles = 0;
static constexpr s32 c_width = 1280, c_height = 800;

static u16 *raw16_buffer1{}, *raw16_buffer2{};
static u8 *raw8_buffer1{}, *raw8_buffer2{};

SDL_Camera* sdl_camera = nullptr;
OrbisCameraConfigExtention output_config0, output_config1;

s32 PS4_SYSV_ABI sceCameraAccGetData() {
    LOG_ERROR(Lib_Camera, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceCameraChangeAppModuleState() {
    LOG_ERROR(Lib_Camera, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceCameraClose(s32 handle) {
    LOG_INFO(Lib_Camera, "called, handle: {}", handle);
    if (handle < 1) {
        return ORBIS_CAMERA_ERROR_PARAM;
    }
    if (!g_library_opened) {
        return ORBIS_CAMERA_ERROR_NOT_OPEN;
    }

    // Decrement handles on close.
    // If no handles remain, then the library itself is considered closed.
    if (--g_handles == 0) {
        g_library_opened = false;
    }

    if (sdl_camera) {
        SDL_CloseCamera(sdl_camera);
    }

    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceCameraCloseByHandle(s32 handle) {
    LOG_DEBUG(Lib_Camera, "called");
    if (handle < 1) {
        return ORBIS_CAMERA_ERROR_PARAM;
    }
    if (!g_library_opened) {
        return ORBIS_CAMERA_ERROR_NOT_OPEN;
    }

    // Decrement handles on close.
    // If no handles remain, then the library itself is considered closed.
    if (--g_handles == 0) {
        g_library_opened = false;
    }
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceCameraGetFrameData(s32 handle, OrbisCameraFrameData* frame_data) {
    if (frame_data == nullptr) {
        return ORBIS_CAMERA_ERROR_PARAM;
    }
    LOG_DEBUG(Lib_Camera, "called, read mode: {:#x}", frame_data->readMode);
    frame_data->status[0] = -1;
    frame_data->status[1] = -1;
    if (handle < 1 || frame_data->sizeThis > 584) {
        return ORBIS_CAMERA_ERROR_PARAM;
    }
    if (!g_library_opened || !sdl_camera) {
        return ORBIS_CAMERA_ERROR_NOT_OPEN;
    }
    if (EmulatorSettings.GetCameraId() == -1) {
        return ORBIS_CAMERA_ERROR_NOT_CONNECTED;
    }
    Uint64 timestampNS = 0;
    static SDL_Surface* frame = nullptr;
    if (frame) { // release previous frame, if it exists
        SDL_ReleaseCameraFrame(sdl_camera, frame);
    }
    frame = SDL_AcquireCameraFrame(sdl_camera, &timestampNS);

    frame_data->status[0] = frame != nullptr ? 1 : -1;
    frame_data->status[1] = frame != nullptr ? 1 : -1;
    if (!frame) {
        switch (output_config0.format.formatLevel0) {
        case ORBIS_CAMERA_FORMAT_YUV422:
            frame_data->pFramePointerList[0][0] = raw16_buffer1;
            break;
        case ORBIS_CAMERA_FORMAT_RAW16:
            frame_data->pFramePointerList[0][0] = raw16_buffer1;
            break;
        case ORBIS_CAMERA_FORMAT_RAW8:
            frame_data->pFramePointerList[0][0] = raw8_buffer1;
            break;
        default:
            UNREACHABLE();
        }
        switch (output_config1.format.formatLevel0) {
        case ORBIS_CAMERA_FORMAT_YUV422:
            frame_data->pFramePointerList[1][0] = raw16_buffer2;
            break;
        case ORBIS_CAMERA_FORMAT_RAW16:
            frame_data->pFramePointerList[1][0] = raw16_buffer2;
            break;
        case ORBIS_CAMERA_FORMAT_RAW8:
            frame_data->pFramePointerList[1][0] = raw8_buffer2;
            break;
        default:
            UNREACHABLE();
        }
        return frame_data->pFramePointerList[0][0] == nullptr ? ORBIS_CAMERA_ERROR_BUSY : ORBIS_OK;
    }

    switch (output_config0.format.formatLevel0) {
    case ORBIS_CAMERA_FORMAT_YUV422:
        std::memcpy(raw16_buffer1, frame->pixels, c_width * c_height * sizeof(u16));
        frame_data->pFramePointerList[0][0] = raw16_buffer1;
        break;
    case ORBIS_CAMERA_FORMAT_RAW16:
        ConvertYUY2ToRAW16((u8*)frame->pixels, raw16_buffer1, c_width, c_height);
        frame_data->pFramePointerList[0][0] = raw16_buffer1;
        break;
    case ORBIS_CAMERA_FORMAT_RAW8:
        ConvertYUY2ToRAW8((u8*)frame->pixels, raw8_buffer1, c_width, c_height);
        frame_data->pFramePointerList[0][0] = raw8_buffer1;
        break;
    default:
        UNREACHABLE();
    }
    switch (output_config1.format.formatLevel0) {
    case ORBIS_CAMERA_FORMAT_YUV422:
        std::memcpy(raw16_buffer2, frame->pixels, c_width * c_height * sizeof(u16));
        frame_data->pFramePointerList[1][0] = raw16_buffer2;
        break;
    case ORBIS_CAMERA_FORMAT_RAW16:
        ConvertYUY2ToRAW16((u8*)frame->pixels, raw16_buffer2, c_width, c_height);
        frame_data->pFramePointerList[1][0] = raw16_buffer2;
        break;
    case ORBIS_CAMERA_FORMAT_RAW8:
        ConvertYUY2ToRAW8((u8*)frame->pixels, raw8_buffer2, c_width, c_height);
        frame_data->pFramePointerList[1][0] = raw8_buffer2;
        break;
    default:
        UNREACHABLE();
    }
    frame_data->meta.format[0][0] = output_config0.format.formatLevel0;
    frame_data->meta.format[1][0] = output_config1.format.formatLevel0;
    frame_data->frameSize[0][0] =
        c_width * c_height * SizeOfBaseFormat(output_config0.format.formatLevel0);
    frame_data->frameSize[1][0] =
        c_width * c_height * SizeOfBaseFormat(output_config1.format.formatLevel0);

    // on older firmwares, this wasn't present, and the original library also checks struct size
    // instead of the SDK version, and without this check, we'd smash the stack in those games
    if (frame_data->sizeThis == 584) {
        // not fully correct, but good enough
        frame_data->pFramePointerListGarlic[0][0] = frame_data->pFramePointerList[0][0];
        frame_data->pFramePointerListGarlic[1][0] = frame_data->pFramePointerList[1][0];
    }
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceCameraIsAttached(s32 index) {
    static bool first_log = true;
    if (first_log) {
        LOG_INFO(Lib_Camera, "called");
        first_log = false;
    } else {
        LOG_DEBUG(Lib_Camera, "called");
    }
    if (index != 0) {
        return ORBIS_CAMERA_ERROR_PARAM;
    }
    // 0 = disconnected, 1 = connected
    return EmulatorSettings.GetCameraId() == -1 ? 0 : 1;
}

s32 PS4_SYSV_ABI sceCameraIsConfigChangeDone() {
    LOG_ERROR(Lib_Camera, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceCameraIsValidFrameData(s32 handle, OrbisCameraFrameData* frame_data) {
    LOG_DEBUG(Lib_Camera, "called");
    if (handle < 1 || frame_data == nullptr || frame_data->sizeThis > 584) {
        return ORBIS_CAMERA_ERROR_PARAM;
    }
    if (!g_library_opened) {
        return ORBIS_CAMERA_ERROR_NOT_OPEN;
    }

    return frame_data->status[0] == 1 && frame_data->status[1] == 1;
}

s32 PS4_SYSV_ABI sceCameraOpen(Libraries::UserService::OrbisUserServiceUserId user_id, s32 type,
                               s32 index, OrbisCameraOpenParameter* param) {
    LOG_INFO(Lib_Camera, "called");
    if (user_id != Libraries::UserService::ORBIS_USER_SERVICE_USER_ID_SYSTEM || type != 0 ||
        index != 0) {
        LOG_ERROR(Lib_Camera, "ORBIS_CAMERA_ERROR_PARAM");
        return ORBIS_CAMERA_ERROR_PARAM;
    }

    static bool buffers_initialized = false;

    if (!buffers_initialized) {
        constexpr s32 camera_system_mem_size = 0xfd0000;
        VAddr camera_garlic_pool = 0xfd0000000;

        s32 ret = g_libkernel->sceKernelMapNamedSystemFlexibleMemory(
            &camera_garlic_pool, camera_system_mem_size,
            (s32)(Core::MemoryProt::CpuReadWrite | Core::MemoryProt::GpuRead), 0,
            "SceCameraGpuGarlicPool");
        ASSERT(ret == ORBIS_OK);

        constexpr s32 raw8_buffer_size = c_width * c_height * sizeof(u8);
        constexpr s32 raw16_buffer_size = c_width * c_height * sizeof(u16);

        u8* remaining_camera_buf = (u8*)camera_garlic_pool;

        raw8_buffer1 = remaining_camera_buf;
        remaining_camera_buf += raw8_buffer_size;
        raw8_buffer2 = remaining_camera_buf;
        remaining_camera_buf += raw8_buffer_size;
        raw16_buffer1 = (u16*)remaining_camera_buf;
        remaining_camera_buf += raw16_buffer_size;
        raw16_buffer2 = (u16*)remaining_camera_buf;
        remaining_camera_buf += raw16_buffer_size;

        ASSERT(remaining_camera_buf <= (u8*)camera_garlic_pool + camera_system_mem_size);

        ASSERT(Core::Memory::Instance()->IsValidGpuMapping((VAddr)camera_garlic_pool,
                                                           camera_system_mem_size));
        buffers_initialized = true;
    }

    g_library_opened = true;
    return ++g_handles;
}

s32 PS4_SYSV_ABI sceCameraOpenByModuleId() {
    LOG_ERROR(Lib_Camera, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceCameraSetAppModuleFocus() {
    LOG_ERROR(Lib_Camera, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceCameraRemoveAppModuleFocus() {
    LOG_ERROR(Lib_Camera, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceCameraStart(s32 handle, OrbisCameraStartParameter* param) {
    LOG_INFO(Lib_Camera, "called");
    if (handle < 1 || param == nullptr || param->sizeThis != sizeof(OrbisCameraStartParameter)) {
        LOG_ERROR(Lib_Camera, "ORBIS_CAMERA_ERROR_PARAM");
        return ORBIS_CAMERA_ERROR_PARAM;
    }
    if (!g_library_opened) {
        LOG_ERROR(Lib_Camera, "ORBIS_CAMERA_ERROR_NOT_OPEN");
        return ORBIS_CAMERA_ERROR_NOT_OPEN;
    }
    if (g_firmware_version >= Common::ElfInfo::FW_250 &&
        (param->formatLevel[0] > 0xf || param->formatLevel[1] > 0xf ||
         (param->formatLevel[0] | param->formatLevel[1]) == 0)) {
        LOG_ERROR(Lib_Camera, "ORBIS_CAMERA_ERROR_FORMAT_UNKNOWN");
        return ORBIS_CAMERA_ERROR_FORMAT_UNKNOWN;
    }

    if (param->formatLevel[0] > 1 || param->formatLevel[1] > 1) {
        LOG_ERROR(Lib_Camera, "Downscaled image retrieval isn't supported yet!");
    }

    SDL_CameraID* devices = NULL;
    int devcount = 0;
    devices = SDL_GetCameras(&devcount);
    if (devices == NULL) {
        LOG_ERROR(Lib_Camera, "Couldn't enumerate camera devices: {}", SDL_GetError());
        return ORBIS_CAMERA_ERROR_FATAL;
    } else if (devcount == 0) {
        LOG_INFO(Lib_Camera, "No camera devices connected");
        return ORBIS_CAMERA_ERROR_NOT_CONNECTED;
    }
    SDL_CameraSpec cam_spec{};
    cam_spec.format = SDL_PIXELFORMAT_YUY2; // to be swizzled
    cam_spec.height = c_height;
    cam_spec.width = c_width;
    cam_spec.framerate_numerator = 60;
    cam_spec.framerate_denominator = 1;
    sdl_camera = SDL_OpenCamera(devices[EmulatorSettings.GetCameraId()], &cam_spec);

    if (!sdl_camera) {
        LOG_ERROR(Lib_Camera, "Failed to open camera: {}", SDL_GetError());
        return ORBIS_CAMERA_ERROR_FATAL;
    }

    LOG_INFO(Lib_Camera, "SDL backend in use: {}", SDL_GetCurrentCameraDriver());
    char const* camera_name = SDL_GetCameraName(devices[EmulatorSettings.GetCameraId()]);
    if (camera_name)
        LOG_INFO(Lib_Camera, "SDL camera name: {}", camera_name);
    SDL_CameraSpec spec;
    SDL_GetCameraFormat(sdl_camera, &spec);
    LOG_INFO(Lib_Camera, "SDL camera format: {:#x}", std::to_underlying(spec.format));
    LOG_INFO(Lib_Camera, "SDL camera framerate: {}",
             (float)spec.framerate_numerator / (float)spec.framerate_denominator);
    LOG_INFO(Lib_Camera, "SDL camera dimensions: {}x{}", spec.width, spec.height);

    SDL_free(devices);

    // "warm up" the device, as recommended by SDL
    u64 timestamp;
    SDL_Surface* frame = nullptr;
    frame = SDL_AcquireCameraFrame(sdl_camera, &timestamp);
    if (!frame) {
        for (int i = 0; i < 1000; i++) {
            frame = SDL_AcquireCameraFrame(sdl_camera, &timestamp);
            if (frame) {
                SDL_ReleaseCameraFrame(sdl_camera, frame);
                break;
            }
            std::this_thread::sleep_for(std::chrono::nanoseconds(10));
        }
    }

    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceCameraStartByHandle(s32 handle, OrbisCameraStartParameter* param) {
    LOG_DEBUG(Lib_Camera, "called");
    if (handle < 1 || param == nullptr || param->sizeThis != sizeof(OrbisCameraStartParameter)) {
        return ORBIS_CAMERA_ERROR_PARAM;
    }
    if (!g_library_opened) {
        return ORBIS_CAMERA_ERROR_NOT_OPEN;
    }

    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceCameraStop(s32 handle) {
    LOG_INFO(Lib_Camera, "called, handle: {}", handle);
    if (handle < 1) {
        return ORBIS_CAMERA_ERROR_PARAM;
    }
    if (!g_library_opened) {
        return ORBIS_CAMERA_ERROR_NOT_OPEN;
    }

    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceCameraStopByHandle(s32 handle) {
    LOG_DEBUG(Lib_Camera, "called");
    return sceCameraStop(handle);
}

void RegisterLib(HleModuleDefinition& module) {
    g_libkernel = &module.AddImports<LibkernelImports>("libkernel", "libkernel", 1);

    g_firmware_version = Core::GetGuestCompiledSdkVersion();

    auto& lib = module.AddLibrary("libSceCamera", 1, "libSceCamera");
    lib.Export<&sceCameraAccGetData>("QhjrPkRPUZQ");
    lib.Export<&sceCameraAudioClose>("UFonL7xopFM");
    lib.Export<&sceCameraAudioGetData>("fkZE7Hup2ro");
    lib.Export<&sceCameraAudioGetData2>("hftC5A1C8OQ");
    lib.Export<&sceCameraAudioOpen>("DhqqFiBU+6g");
    lib.Export<&sceCameraAudioReset>("wyU98EXAYxU");
    lib.Export<&sceCameraChangeAppModuleState>("Y0pCDajzkVQ");
    lib.Export<&sceCameraClose>("OMS9LlcrvBo");
    lib.Export<&sceCameraCloseByHandle>("ztqH5qNTpTk");
    lib.Export<&sceCameraDeviceOpen>("nBH6i2s4Glc");
    lib.Export<&sceCameraGetAttribute>("0btIPD5hg5A");
    lib.Export<&sceCameraGetAutoExposureGain>("oEi6vM-3E2c");
    lib.Export<&sceCameraGetAutoWhiteBalance>("qTPRMh4eY60");
    lib.Export<&sceCameraGetCalibData>("hHA1frlMxYE");
    lib.Export<&sceCameraGetCalibDataFromDevice>("5Oie5RArfWs");
    lib.Export<&sceCameraGetCalibrationData>("RHYJ7GKOSMg");
    lib.Export<&sceCameraGetConfig>("ZaqmGEtYuL0");
    lib.Export<&sceCameraGetContrast>("a5xFueMZIMs");
    lib.Export<&sceCameraGetDefectivePixelCancellation>("tslCukqFE+E");
    lib.Export<&sceCameraGetDeviceConfig>("DSOLCrc3Kh8");
    lib.Export<&sceCameraGetDeviceConfigWithoutHandle>("n+rFeP1XXyM");
    lib.Export<&sceCameraGetDeviceID>("jTJCdyv9GLU");
    lib.Export<&sceCameraGetDeviceIDWithoutOpen>("-H3UwGQvNZI");
    lib.Export<&sceCameraGetDeviceInfo>("WZpxnSAM-ds");
    lib.Export<&sceCameraGetExposureGain>("ObIste7hqdk");
    lib.Export<&sceCameraGetFrameData>("mxgMmR+1Kr0");
    lib.Export<&sceCameraGetGamma>("WVox2rwGuSc");
    lib.Export<&sceCameraGetHue>("zrIUDKZx0iE");
    lib.Export<&sceCameraGetLensCorrection>("XqYRHc4aw3w");
    lib.Export<&sceCameraGetMmapConnectedCount>("B260o9pSzM8");
    lib.Export<&sceCameraGetProductInfo>("ULxbwqiYYuU");
    lib.Export<&sceCameraGetRegister>("olojYZKYiYs");
    lib.Export<&sceCameraGetRegistryInfo>("hawKak+Auw4");
    lib.Export<&sceCameraGetSaturation>("RTDOsWWqdME");
    lib.Export<&sceCameraGetSharpness>("c6Fp9M1EXXc");
    lib.Export<&sceCameraGetVrCaptureInfo>("IAz2HgZQWzE");
    lib.Export<&sceCameraGetWhiteBalance>("HX5524E5tMY");
    lib.Export<&sceCameraInitializeRegistryCalibData>("0wnf2a60FqI");
    lib.Export<&sceCameraIsAttached>("p6n3Npi3YY4");
    lib.Export<&sceCameraIsConfigChangeDone>("wQfd7kfRZvo");
    lib.Export<&sceCameraIsValidFrameData>("U3BVwQl2R5Q");
    lib.Export<&sceCameraOpen>("BHn83xrF92E");
    lib.Export<&sceCameraOpenByModuleId>("eTywOSWsEiI");
    lib.Export<&sceCameraRemoveAppModuleFocus>("py8p6kZcHmA");
    lib.Export<&sceCameraSetAppModuleFocus>("j5isFVIlZLk");
    lib.Export<&sceCameraSetAttribute>("doPlf33ab-U");
    lib.Export<&sceCameraSetAttributeInternal>("96F7zp1Xo+k");
    lib.Export<&sceCameraSetAutoExposureGain>("yfSdswDaElo");
    lib.Export<&sceCameraSetAutoWhiteBalance>("zIKL4kZleuc");
    lib.Export<&sceCameraSetCalibData>("LEMk5cTHKEA");
    lib.Export<&sceCameraSetConfig>("VQ+5kAqsE2Q");
    lib.Export<&sceCameraSetConfigInternal>("9+SNhbctk64");
    lib.Export<&sceCameraSetContrast>("3i5MEzrC1pg");
    lib.Export<&sceCameraSetDebugStop>("vejouEusC7g");
    lib.Export<&sceCameraSetDefectivePixelCancellation>("jMv40y2A23g");
    lib.Export<&sceCameraSetDefectivePixelCancellationInternal>("vER3cIMBHqI");
    lib.Export<&sceCameraSetExposureGain>("wgBMXJJA6K4");
    lib.Export<&sceCameraSetForceActivate>("jeTpU0MqKU0");
    lib.Export<&sceCameraSetGamma>("lhEIsHzB8r4");
    lib.Export<&sceCameraSetHue>("QI8GVJUy2ZY");
    lib.Export<&sceCameraSetLensCorrection>("K7W7H4ZRwbc");
    lib.Export<&sceCameraSetLensCorrectionInternal>("eHa3vhGu2rQ");
    lib.Export<&sceCameraSetProcessFocus>("lS0tM6n+Q5E");
    lib.Export<&sceCameraSetProcessFocusByHandle>("NVITuK83Z7o");

    lib.Export<&sceCameraSetRegister>("8MjO05qk5hA");
    lib.Export<&sceCameraSetSaturation>("bSKEi2PzzXI");
    lib.Export<&sceCameraSetSharpness>("P-7MVfzvpsM");
    lib.Export<&sceCameraSetTrackerMode>("3VJOpzKoIeM");
    lib.Export<&sceCameraSetUacModeInternal>("nnR7KAIDPv8");
    lib.Export<&sceCameraSetVideoSync>("wpeyFwJ+UEI");
    lib.Export<&sceCameraSetVideoSyncInternal>("8WtmqmE4edw");
    lib.Export<&sceCameraSetWhiteBalance>("k3zPIcgFNv0");
    lib.Export<&sceCameraStart>("9EpRYMy7rHU");
    lib.Export<&sceCameraStartByHandle>("cLxF1QtHch0");
    lib.Export<&sceCameraStop>("2G2C0nmd++M");
    lib.Export<&sceCameraStopByHandle>("+X1Kgnn3bzg");
};

} // namespace Libraries::Camera