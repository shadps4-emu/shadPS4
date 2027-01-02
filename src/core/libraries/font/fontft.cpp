// SPDX-FileCopyrightText: Copyright 2024-2027 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "common/logging.h"
#include "core/libraries/error_codes.h"
#include "core/libraries/font/font.h"
#include "core/libraries/font/font_internal.h"
#include "core/libraries/font/fontft.h"
#include "core/libraries/font/fontft_internal.h"
#include "core/libraries/libs.h"

namespace Libraries::FontFt {

s32 PS4_SYSV_ABI sceFontFtInitAliases() {
    LOG_ERROR(Lib_FontFt, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceFontFtSetAliasFont() {
    LOG_ERROR(Lib_FontFt, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceFontFtSetAliasPath() {
    LOG_ERROR(Lib_FontFt, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceFontFtSupportBdf() {
    LOG_ERROR(Lib_FontFt, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceFontFtSupportCid() {
    LOG_ERROR(Lib_FontFt, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceFontFtSupportFontFormats() {
    LOG_ERROR(Lib_FontFt, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceFontFtSupportOpenType() {
    LOG_ERROR(Lib_FontFt, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceFontFtSupportOpenTypeOtf() {
    LOG_ERROR(Lib_FontFt, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceFontFtSupportOpenTypeTtf() {
    LOG_ERROR(Lib_FontFt, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceFontFtSupportPcf() {
    LOG_ERROR(Lib_FontFt, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceFontFtSupportPfr() {
    LOG_ERROR(Lib_FontFt, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceFontFtSupportSystemFonts() {
    LOG_ERROR(Lib_FontFt, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceFontFtSupportTrueType() {
    LOG_ERROR(Lib_FontFt, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceFontFtSupportTrueTypeGx() {
    LOG_ERROR(Lib_FontFt, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceFontFtSupportType1() {
    LOG_ERROR(Lib_FontFt, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceFontFtSupportType42() {
    LOG_ERROR(Lib_FontFt, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceFontFtSupportWinFonts() {
    LOG_ERROR(Lib_FontFt, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceFontFtTermAliases() {
    LOG_ERROR(Lib_FontFt, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceFontSelectGlyphsFt() {
    LOG_ERROR(Lib_FontFt, "(STUBBED) called");
    return ORBIS_OK;
}

const OrbisFontLibrarySelection* PS4_SYSV_ABI sceFontSelectLibraryFt(int value) {
    LOG_INFO(Lib_FontFt, "called");
    LOG_DEBUG(Lib_FontFt, "params:\nvalue: {}\n", value);
    if (value == 0) {
        return Libraries::FontFt::Internal::GetDriverTable();
    }
    return nullptr;
}

const OrbisFontRendererSelection* PS4_SYSV_ABI sceFontSelectRendererFt(int value) {
    LOG_INFO(Lib_FontFt, "called");
    LOG_DEBUG(Lib_FontFt, "params:\nvalue: {}\n", value);
    if (value == 0) {
        return Libraries::FontFt::Internal::GetRendererSelectionTable();
    }
    return nullptr;
}

void RegisterLib(HleModuleDefinition& module) {
    auto& lib = module.AddLibrary("libSceFontFt", 1, "libSceFontFt");
    lib.Export<&sceFontFtInitAliases>("e60aorDdpB8");
    lib.Export<&sceFontFtSetAliasFont>("BxcmiMc3UaA");
    lib.Export<&sceFontFtSetAliasPath>("MEWjebIzDEI");
    lib.Export<&sceFontFtSupportBdf>("ZcQL0iSjvFw");
    lib.Export<&sceFontFtSupportCid>("LADHEyFTxRQ");
    lib.Export<&sceFontFtSupportFontFormats>("+jqQjsancTs");
    lib.Export<&sceFontFtSupportOpenType>("oakL15-mBtc");
    lib.Export<&sceFontFtSupportOpenTypeOtf>("dcQeaDr8UJc");
    lib.Export<&sceFontFtSupportOpenTypeTtf>("2KXS-HkZT3c");
    lib.Export<&sceFontFtSupportPcf>("H0mJnhKwV-s");
    lib.Export<&sceFontFtSupportPfr>("S2mw3sYplAI");
    lib.Export<&sceFontFtSupportSystemFonts>("+ehNXJPUyhk");
    lib.Export<&sceFontFtSupportTrueType>("4BAhDLdrzUI");
    lib.Export<&sceFontFtSupportTrueTypeGx>("Utlzbdf+g9o");
    lib.Export<&sceFontFtSupportType1>("nAfQ6qaL1fU");
    lib.Export<&sceFontFtSupportType42>("X9+pzrGtBus");
    lib.Export<&sceFontFtSupportWinFonts>("w0hI3xsK-hc");
    lib.Export<&sceFontFtTermAliases>("w5sfH9r8ZJ4");
    lib.Export<&sceFontSelectGlyphsFt>("ojW+VKl4Ehs");
    lib.Export<&sceFontSelectLibraryFt>("oM+XCzVG3oM");
    lib.Export<&sceFontSelectRendererFt>("Xx974EW-QFY");
};

} // namespace Libraries::FontFt
