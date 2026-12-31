// SPDX-FileCopyrightText: Copyright 2024-2027 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <common/singleton.h>
#include "common/logging/log.h"
#include "core/libraries/error_codes.h"
#include "core/libraries/libs.h"
#include "core/libraries/move/move.h"
#include "core/libraries/move/move_error.h"
#include "input/controller.h"
#include "move.h"

auto controllers = *Common::Singleton<Input::GameControllers>::Instance();

namespace Libraries::Move {

static bool g_library_initialized = false;

s32 PS4_SYSV_ABI sceMoveInit() {
    if (g_library_initialized) {
        return ORBIS_MOVE_ERROR_ALREADY_INIT;
    }
    LOG_WARNING(Lib_Move, "Move controllers are not fully supported yet");
    g_library_initialized = true;
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceMoveOpen(Libraries::UserService::OrbisUserServiceUserId user_id, s32 type,
                             s32 index) {
    LOG_DEBUG(Lib_Move, "called");
    if (!g_library_initialized) {
        return ORBIS_MOVE_ERROR_NOT_INIT;
    }
    // Even when no controllers are connected, this returns a proper handle.
    // Internal libSceVrTracker logic requires this handle to be different from other devices.
    static s32 handle = 0x30b0000;
    return handle += 0x100;
}

s32 PS4_SYSV_ABI sceMoveGetDeviceInfo(s32 handle, OrbisMoveDeviceInfo* info) {
    LOG_TRACE(Lib_Move, "called");
    if (!g_library_initialized) {
        return ORBIS_MOVE_ERROR_NOT_INIT;
    }
    if (info == nullptr) {
        return ORBIS_MOVE_ERROR_INVALID_ARG;
    }
    return ORBIS_MOVE_ERROR_NO_CONTROLLER_CONNECTED;
}

static OrbisMoveButtonDataOffset PadToMoveOffset(Libraries::Pad::OrbisPadButtonDataOffset p) {
    OrbisMoveButtonDataOffset m{};
    using OPBDO = Libraries::Pad::OrbisPadButtonDataOffset;
    using OMBDO = OrbisMoveButtonDataOffset;
#define CONVERT(_pad, _move)                                                                       \
    do {                                                                                           \
        if (True(p & OPBDO::_pad))                                                                 \
            m |= OMBDO::_move;                                                                     \
    } while (0)
    CONVERT(Circle, Circle);
    CONVERT(Cross, Cross);
    CONVERT(Square, Square);
    CONVERT(Triangle, Triangle);
    CONVERT(Options, Start);
    CONVERT(R2, T);
    CONVERT(L1, Move);
#undef CONVERT
    return m;
}

s32 PS4_SYSV_ABI sceMoveReadStateLatest(s32 handle, OrbisMoveData* data) {
    if (!g_library_initialized) {
        return ORBIS_MOVE_ERROR_NOT_INIT;
    }
    if (data == nullptr) {
        return ORBIS_MOVE_ERROR_INVALID_ARG;
    }
    if (!controllers.moves(0)->m_sdl_gamepad) {
        return ORBIS_MOVE_ERROR_NO_CONTROLLER_CONNECTED;
    }
    LOG_DEBUG(Lib_Move, "called");
    auto m = controllers.moves(0);
    Input::State s{};
    s = m->ReadState();
    data->button_data.trigger_data = u16(s.axes[std::to_underlying(Input::Axis::TriggerRight)]);
    data->button_data.button_data = std::to_underlying(PadToMoveOffset(s.buttonsState));
    data->accelerometer[0] = s.acceleration.x;
    data->accelerometer[1] = s.acceleration.y;
    data->accelerometer[2] = s.acceleration.z;
    data->gyro[0] = s.angularVelocity.x;
    data->gyro[1] = s.angularVelocity.y;
    data->gyro[2] = s.angularVelocity.z;
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceMoveReadStateRecent(s32 handle, s64 timestamp, OrbisMoveData* data,
                                        s32* out_count) {
    LOG_TRACE(Lib_Move, "called");
    if (!g_library_initialized) {
        return ORBIS_MOVE_ERROR_NOT_INIT;
    }
    if (timestamp < 0 || data == nullptr || out_count == nullptr) {
        return ORBIS_MOVE_ERROR_INVALID_ARG;
    }
    return ORBIS_MOVE_ERROR_NO_CONTROLLER_CONNECTED;
}

s32 PS4_SYSV_ABI sceMoveGetExtensionPortInfo(s32 handle, void* data) {
    LOG_TRACE(Lib_Move, "called");
    if (!g_library_initialized) {
        return ORBIS_MOVE_ERROR_NOT_INIT;
    }
    if (data == nullptr) {
        return ORBIS_MOVE_ERROR_INVALID_ARG;
    }
    return ORBIS_MOVE_ERROR_NO_CONTROLLER_CONNECTED;
}

s32 PS4_SYSV_ABI sceMoveSetVibration(s32 handle, u8 intensity) {
    LOG_TRACE(Lib_Move, "called");
    if (!g_library_initialized) {
        return ORBIS_MOVE_ERROR_NOT_INIT;
    }
    if (!controllers.moves(0)->m_sdl_gamepad) {
        return ORBIS_MOVE_ERROR_NO_CONTROLLER_CONNECTED;
    }
    controllers.moves(0)->SetVibration(0, intensity);
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceMoveSetLightSphere(s32 handle, u8 red, u8 green, u8 blue) {
    LOG_DEBUG(Lib_Move, "called");
    if (!g_library_initialized) {
        return ORBIS_MOVE_ERROR_NOT_INIT;
    }
    if (!controllers.moves(0)->m_sdl_gamepad) {
        return ORBIS_MOVE_ERROR_NO_CONTROLLER_CONNECTED;
    }
    controllers.moves(0)->SetLightBarRGB(red, green, blue);
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceMoveResetLightSphere(s32 handle) {
    LOG_TRACE(Lib_Move, "called");
    if (!g_library_initialized) {
        return ORBIS_MOVE_ERROR_NOT_INIT;
    }
    // Returns success, even if no controllers are connected.
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceMoveClose(s32 handle) {
    LOG_DEBUG(Lib_Move, "called");
    if (!g_library_initialized) {
        return ORBIS_MOVE_ERROR_NOT_INIT;
    }
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceMoveTerm() {
    LOG_DEBUG(Lib_Move, "called");
    if (!g_library_initialized) {
        return ORBIS_MOVE_ERROR_NOT_INIT;
    }
    g_library_initialized = false;
    return ORBIS_OK;
}

void RegisterLib(HleModuleDefinition& module) {
    auto& lib = module.AddLibrary("libSceMove", 1, "libSceMove");
    lib.Export<&sceMoveInit>("j1ITE-EoJmE");
    lib.Export<&sceMoveOpen>("HzC60MfjJxU");
    lib.Export<&sceMoveGetDeviceInfo>("GWXTyxs4QbE");
    lib.Export<&sceMoveReadStateLatest>("ttU+JOhShl4");
    lib.Export<&sceMoveReadStateRecent>("f2bcpK6kJfg");
    lib.Export<&sceMoveGetExtensionPortInfo>("y5h7f8H1Jnk");
    lib.Export<&sceMoveSetVibration>("IFQwtT2CeY0");
    lib.Export<&sceMoveSetLightSphere>("T8KYHPs1JE8");
    lib.Export<&sceMoveResetLightSphere>("zuxWAg3HAac");
    lib.Export<&sceMoveClose>("XX6wlxpHyeo");
    lib.Export<&sceMoveTerm>("tsZi60H4ypY");
};

} // namespace Libraries::Move