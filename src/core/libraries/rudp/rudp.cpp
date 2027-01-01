// SPDX-FileCopyrightText: Copyright 2026-2027 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "common/logging.h"
#include "core/libraries/error_codes.h"
#include "core/libraries/libs.h"
#include "core/libraries/rudp/rudp.h"

namespace Libraries::Rudp {

s32 PS4_SYSV_ABI sceRudpAccept() {
    LOG_ERROR(Lib_Rudp, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceRudpActivate() {
    LOG_ERROR(Lib_Rudp, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceRudpBind() {
    LOG_ERROR(Lib_Rudp, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceRudpCreateContext() {
    LOG_ERROR(Lib_Rudp, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceRudpEnableInternalIOThread() {
    LOG_ERROR(Lib_Rudp, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceRudpEnableInternalIOThread2() {
    LOG_ERROR(Lib_Rudp, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceRudpEnd() {
    LOG_ERROR(Lib_Rudp, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceRudpFlush() {
    LOG_ERROR(Lib_Rudp, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceRudpGetContextStatus() {
    LOG_ERROR(Lib_Rudp, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceRudpGetLocalInfo() {
    LOG_ERROR(Lib_Rudp, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceRudpGetMaxSegmentSize() {
    LOG_ERROR(Lib_Rudp, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceRudpGetNumberOfPacketsToRead() {
    LOG_ERROR(Lib_Rudp, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceRudpGetOption() {
    LOG_ERROR(Lib_Rudp, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceRudpGetRemoteInfo() {
    LOG_ERROR(Lib_Rudp, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceRudpGetSizeReadable() {
    LOG_ERROR(Lib_Rudp, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceRudpGetSizeWritable() {
    LOG_ERROR(Lib_Rudp, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceRudpGetStatus() {
    LOG_ERROR(Lib_Rudp, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceRudpInit() {
    LOG_ERROR(Lib_Rudp, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceRudpInitiate() {
    LOG_ERROR(Lib_Rudp, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceRudpListen() {
    LOG_ERROR(Lib_Rudp, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceRudpNetFlush() {
    LOG_ERROR(Lib_Rudp, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceRudpNetReceived() {
    LOG_ERROR(Lib_Rudp, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceRudpPollCancel() {
    LOG_ERROR(Lib_Rudp, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceRudpPollControl() {
    LOG_ERROR(Lib_Rudp, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceRudpPollCreate() {
    LOG_ERROR(Lib_Rudp, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceRudpPollDestroy() {
    LOG_ERROR(Lib_Rudp, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceRudpPollWait() {
    LOG_ERROR(Lib_Rudp, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceRudpProcessEvents() {
    LOG_ERROR(Lib_Rudp, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceRudpRead() {
    LOG_ERROR(Lib_Rudp, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceRudpSetEventHandler() {
    LOG_ERROR(Lib_Rudp, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceRudpSetMaxSegmentSize() {
    LOG_ERROR(Lib_Rudp, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceRudpSetOption() {
    LOG_ERROR(Lib_Rudp, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceRudpTerminate() {
    LOG_ERROR(Lib_Rudp, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceRudpWrite() {
    LOG_ERROR(Lib_Rudp, "(STUBBED) called");
    return ORBIS_OK;
}

void RegisterLib(HleModuleDefinition& module) {
    auto& lib = module.AddLibrary("libSceRudp", 1, "libSceRudp");
    lib.Export<&sceRudpAccept>("uQiK7fjU6y8");
    lib.Export<&sceRudpActivate>("J-6d0WTjzMc");
    lib.Export<&sceRudpBind>("l4SLBpKUDK4");
    lib.Export<&sceRudpCreateContext>("CAbbX6BuQZ0");
    lib.Export<&sceRudpEnableInternalIOThread>("6PBNpsgyaxw");
    lib.Export<&sceRudpEnableInternalIOThread2>("fJ51weR1WAI");
    lib.Export<&sceRudpEnd>("3hBvwqEwqj8");
    lib.Export<&sceRudpFlush>("Ms0cLK8sTtE");
    lib.Export<&sceRudpGetContextStatus>("wIJsiqY+BMk");
    lib.Export<&sceRudpGetLocalInfo>("2G7-vVz9SIg");
    lib.Export<&sceRudpGetMaxSegmentSize>("vfrL8gPlm2Y");
    lib.Export<&sceRudpGetNumberOfPacketsToRead>("Px0miD2LuW0");
    lib.Export<&sceRudpGetOption>("mCQIhSmCP6o");
    lib.Export<&sceRudpGetRemoteInfo>("Qignjmfgha0");
    lib.Export<&sceRudpGetSizeReadable>("sAZqO2+5Qqo");
    lib.Export<&sceRudpGetSizeWritable>("fRc1ahQppR4");
    lib.Export<&sceRudpGetStatus>("i3STzxuwPx0");
    lib.Export<&sceRudpInit>("amuBfI-AQc4");
    lib.Export<&sceRudpInitiate>("szEVu+edXV4");
    lib.Export<&sceRudpListen>("tYVWcWDnctE");
    lib.Export<&sceRudpNetFlush>("+BJ9svDmjYs");
    lib.Export<&sceRudpNetReceived>("vPzJldDSxXc");
    lib.Export<&sceRudpPollCancel>("yzeXuww-UWg");
    lib.Export<&sceRudpPollControl>("haMpc7TFx0A");
    lib.Export<&sceRudpPollCreate>("MVbmLASjn5M");
    lib.Export<&sceRudpPollDestroy>("LjwbHpEeW0A");
    lib.Export<&sceRudpPollWait>("M6ggviwXpLs");
    lib.Export<&sceRudpProcessEvents>("9U9m1YH0ScQ");
    lib.Export<&sceRudpRead>("rZqWV3eXgOA");
    lib.Export<&sceRudpSetEventHandler>("SUEVes8gvmw");
    lib.Export<&sceRudpSetMaxSegmentSize>("beAsSTVWVPQ");
    lib.Export<&sceRudpSetOption>("0yzYdZf0IwE");
    lib.Export<&sceRudpTerminate>("OMYRTU0uc4w");
    lib.Export<&sceRudpWrite>("KaPL3fbTLCA");
};

} // namespace Libraries::Rudp