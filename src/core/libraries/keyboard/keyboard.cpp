// SPDX-FileCopyrightText: Copyright 2024-2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "common/logging/log.h"
#include "core/libraries/error_codes.h"
#include "core/libraries/keyboard/keyboard.h"
#include "core/libraries/libs.h"

#include "SDL3/SDL_keyboard.h"
#include "core/emulator_settings.h"
#include "keyboard.h"

namespace Libraries::Keyboard {

s32 PS4_SYSV_ABI sceKeyboardClose() {
    LOG_ERROR(Lib_Keyboard, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceKeyboardConnectPort() {
    LOG_ERROR(Lib_Keyboard, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceKeyboardDebugGetDeviceId() {
    LOG_ERROR(Lib_Keyboard, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceKeyboardDeviceOpen() {
    LOG_ERROR(Lib_Keyboard, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceKeyboardDisconnectDevice() {
    LOG_ERROR(Lib_Keyboard, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceKeyboardDisconnectPort() {
    LOG_ERROR(Lib_Keyboard, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceKeyboardGetConnection() {
    LOG_ERROR(Lib_Keyboard, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceKeyboardGetDeviceInfo() {
    LOG_ERROR(Lib_Keyboard, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceKeyboardGetKey2Char() {
    LOG_ERROR(Lib_Keyboard, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceKeyboardInit() {
    LOG_ERROR(Lib_Keyboard, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceKeyboardMbusInit() {
    LOG_ERROR(Lib_Keyboard, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceKeyboardOpen() {
    LOG_ERROR(Lib_Keyboard, "(STUBBED) called");
    return 1;
}

s32 PS4_SYSV_ABI sceKeyboardRead() {
    LOG_ERROR(Lib_Keyboard, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceKeyboardReadState(s32 handle, OrbisKeyboardData* data) {
    LOG_DEBUG(Lib_Keyboard, "(DUMMY) called");
    if (handle != 1) {
        return ORBIS_KEYBOARD_ERROR_INVALID_HANDLE;
    }
    if (!EmulatorSettings.IsKeyboardUsedAsKeyboard()) {
        data->nkeys = 0;
        return ORBIS_OK;
    }
    static bool prev_state[SDL_SCANCODE_COUNT]{};
    s32 numkeys;
    auto buf = SDL_GetKeyboardState(&numkeys);
    int j = 0;
    for (int i = 0; i < SDL_SCANCODE_COUNT; i++) {
        if (buf[i]) {
            data->keycodes[j++] = i;
        }
    }
    data->nkeys = j;
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceKeyboardSetProcessFocus() {
    LOG_ERROR(Lib_Keyboard, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceKeyboardSetProcessPrivilege() {
    LOG_ERROR(Lib_Keyboard, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI Func_97BEA3A6D1DF8B33() {
    LOG_ERROR(Lib_Keyboard, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceDbgKeyboardClose() {
    LOG_ERROR(Lib_Keyboard, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceDbgKeyboardGetKey2Char() {
    LOG_ERROR(Lib_Keyboard, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceDbgKeyboardInit() {
    LOG_ERROR(Lib_Keyboard, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceDbgKeyboardOpen() {
    LOG_ERROR(Lib_Keyboard, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceDbgKeyboardRead() {
    LOG_ERROR(Lib_Keyboard, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceDbgKeyboardReadState() {
    LOG_ERROR(Lib_Keyboard, "(STUBBED) called");
    return ORBIS_OK;
}

bool PushSDLEvent(SDL_Event& e) {
    if (!EmulatorSettings.IsKeyboardUsedAsKeyboard()) {
        return false;
    }
    return e.type == SDL_EVENT_KEY_DOWN || e.type == SDL_EVENT_KEY_UP;
}

void RegisterLib(HleModuleDefinition& module) {

    auto& lib = module.AddLibrary("libSceKeyboard", 1, "libSceKeyboard");
    lib.Export<&sceKeyboardClose>("0LWei+c7RNc");
    lib.Export<&sceKeyboardConnectPort>("cKyUWdEKBME");
    lib.Export<&sceKeyboardDebugGetDeviceId>("qkHOAYtCFxg");
    lib.Export<&sceKeyboardDeviceOpen>("0lAFLqZonXI");
    lib.Export<&sceKeyboardDisconnectDevice>("DhTavziiZ80");
    lib.Export<&sceKeyboardDisconnectPort>("Hdm6rO0xlnw");
    lib.Export<&sceKeyboardGetConnection>("XNArvUsT18s");
    lib.Export<&sceKeyboardGetDeviceInfo>("84mvEJFMYK4");
    lib.Export<&sceKeyboardGetKey2Char>("yO9JwdRhtSA");
    lib.Export<&sceKeyboardInit>("wadT3QBCGY0");
    lib.Export<&sceKeyboardMbusInit>("6zKouhabgjM");
    lib.Export<&sceKeyboardOpen>("HJ+KnEHcaxI");
    lib.Export<&sceKeyboardRead>("xybbGMCr738");
    lib.Export<&sceKeyboardReadState>("6HpE68bzX6M");
    lib.Export<&sceKeyboardSetProcessFocus>("jqRcNtZmLuE");
    lib.Export<&sceKeyboardSetProcessPrivilege>("K1A7IJp5xYc");
    lib.Export<&Func_97BEA3A6D1DF8B33>("l76jptHfizM");

    auto& lib_dbg = module.AddLibrary("libSceDbgKeyboard", 1, "libSceKeyboard");
    lib_dbg.Export<&sceDbgKeyboardClose>("FU9dBtKaM90");
    lib_dbg.Export<&sceDbgKeyboardGetKey2Char>("61ykjnH3AR4");
    lib_dbg.Export<&sceDbgKeyboardInit>("bRuUeIPXFDM");
    lib_dbg.Export<&sceDbgKeyboardOpen>("TESmX5D-i54");
    lib_dbg.Export<&sceDbgKeyboardRead>("vKbf07G7KPE");
    lib_dbg.Export<&sceDbgKeyboardReadState>("HJMS5pu4dvY");
}

} // namespace Libraries::Keyboard
