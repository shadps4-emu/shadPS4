// SPDX-FileCopyrightText: Copyright 2025-2027 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "common/logging.h"
#include "common/singleton.h"
#include "core/libraries/libs.h"
#include "core/libraries/pad/pad.h"
#include "core/libraries/pad/pad_errors.h"
#include "input/controller.h"
#include "system_gesture.h"

namespace Libraries::SystemGesture {

using Input::GameController;

int PS4_SYSV_ABI sceSystemGestureAppendTouchRecognizer() {
    LOG_ERROR(Lib_SystemGesture, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemGestureClose() {
    LOG_ERROR(Lib_SystemGesture, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemGestureCreateTouchRecognizer() {
    LOG_ERROR(Lib_SystemGesture, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemGestureFinalizePrimitiveTouchRecognizer() {
    LOG_ERROR(Lib_SystemGesture, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemGestureGetPrimitiveTouchEventByIndex() {
    LOG_ERROR(Lib_SystemGesture, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemGestureGetPrimitiveTouchEventByPrimitiveID() {
    LOG_ERROR(Lib_SystemGesture, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemGestureGetPrimitiveTouchEvents() {
    LOG_ERROR(Lib_SystemGesture, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemGestureGetPrimitiveTouchEventsCount() {
    LOG_ERROR(Lib_SystemGesture, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemGestureGetTouchEventByEventID() {
    LOG_ERROR(Lib_SystemGesture, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemGestureGetTouchEventByIndex() {
    LOG_ERROR(Lib_SystemGesture, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemGestureGetTouchEvents() {
    LOG_ERROR(Lib_SystemGesture, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemGestureGetTouchEventsCount() {
    LOG_ERROR(Lib_SystemGesture, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemGestureGetTouchRecognizerInformation() {
    LOG_ERROR(Lib_SystemGesture, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemGestureInitializePrimitiveTouchRecognizer() {
    LOG_ERROR(Lib_SystemGesture, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemGestureOpen() {
    LOG_ERROR(Lib_SystemGesture, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemGestureRemoveTouchRecognizer() {
    LOG_ERROR(Lib_SystemGesture, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemGestureResetPrimitiveTouchRecognizer() {
    LOG_ERROR(Lib_SystemGesture, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemGestureResetTouchRecognizer() {
    LOG_ERROR(Lib_SystemGesture, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemGestureUpdateAllTouchRecognizer() {
    LOG_ERROR(Lib_SystemGesture, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemGestureUpdatePrimitiveTouchRecognizer() {
    LOG_ERROR(Lib_SystemGesture, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemGestureUpdateTouchRecognizer() {
    LOG_ERROR(Lib_SystemGesture, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemGestureUpdateTouchRecognizerRectangle() {
    LOG_ERROR(Lib_SystemGesture, "(STUBBED) called");
    return ORBIS_OK;
}

void RegisterLib(HleModuleDefinition& module) {
    auto& lib = module.AddLibrary("libSceSystemGesture", 1, "libSceSystemGesture");
    lib.Export<&sceSystemGestureAppendTouchRecognizer>("1MMK0W-kMgA");
    lib.Export<&sceSystemGestureClose>("j4yXIA2jJ68");
    lib.Export<&sceSystemGestureCreateTouchRecognizer>("FWF8zkhr854");
    lib.Export<&sceSystemGestureFinalizePrimitiveTouchRecognizer>("3QYCmMlOlCY");
    lib.Export<&sceSystemGestureGetPrimitiveTouchEventByIndex>("KAeP0+cQPVU");
    lib.Export<&sceSystemGestureGetPrimitiveTouchEventByPrimitiveID>("yBaQ0h9m1NM");
    lib.Export<&sceSystemGestureGetPrimitiveTouchEvents>("L8YmemOeSNY");
    lib.Export<&sceSystemGestureGetPrimitiveTouchEventsCount>("JhwByySf9FY");
    lib.Export<&sceSystemGestureGetTouchEventByEventID>("lpsXm7tzeoc");
    lib.Export<&sceSystemGestureGetTouchEventByIndex>("TSKvgSz5ChU");
    lib.Export<&sceSystemGestureGetTouchEvents>("fLTseA7XiWY");
    lib.Export<&sceSystemGestureGetTouchEventsCount>("h8uongcBNVs");
    lib.Export<&sceSystemGestureGetTouchRecognizerInformation>("0KrW5eMnrwY");
    lib.Export<&sceSystemGestureInitializePrimitiveTouchRecognizer>("3pcAvmwKCvM");
    lib.Export<&sceSystemGestureOpen>("qpo-mEOwje0");
    lib.Export<&sceSystemGestureRemoveTouchRecognizer>("ELvBVG-LKT0");
    lib.Export<&sceSystemGestureResetPrimitiveTouchRecognizer>("o11J529VaAE");
    lib.Export<&sceSystemGestureResetTouchRecognizer>("oBuH3zFWYIg");
    lib.Export<&sceSystemGestureUpdateAllTouchRecognizer>("wPJGwI2RM2I");
    lib.Export<&sceSystemGestureUpdatePrimitiveTouchRecognizer>("GgFMb22sbbI");
    lib.Export<&sceSystemGestureUpdateTouchRecognizer>("j4h82CQWENo");
    lib.Export<&sceSystemGestureUpdateTouchRecognizerRectangle>("4WOA1eTx3V8");
}

} // namespace Libraries::SystemGesture
