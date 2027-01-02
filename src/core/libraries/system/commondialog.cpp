// SPDX-FileCopyrightText: Copyright 2024-2027 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "common/logging.h"
#include "core/libraries/error_codes.h"
#include "core/libraries/libs.h"
#include "core/libraries/system/commondialog.h"

namespace Libraries::CommonDialog {

bool g_isInitialized = false;
bool g_isUsed = false;

int PS4_SYSV_ABI _ZN3sce16CommonDialogUtil12getSelfAppIdEv() {
    LOG_ERROR(Lib_CommonDlg, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI _ZN3sce16CommonDialogUtil6Client11closeModuleEv() {
    LOG_ERROR(Lib_CommonDlg, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI _ZN3sce16CommonDialogUtil6Client11updateStateEv() {
    LOG_ERROR(Lib_CommonDlg, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI _ZN3sce16CommonDialogUtil6Client15launchCmnDialogEv() {
    LOG_ERROR(Lib_CommonDlg, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI _ZN3sce16CommonDialogUtil6ClientD0Ev() {
    LOG_ERROR(Lib_CommonDlg, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI _ZN3sce16CommonDialogUtil6ClientD1Ev() {
    LOG_ERROR(Lib_CommonDlg, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI _ZN3sce16CommonDialogUtil6ClientD2Ev() {
    LOG_ERROR(Lib_CommonDlg, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI _ZNK3sce16CommonDialogUtil6Client10isCloseReqEv() {
    LOG_ERROR(Lib_CommonDlg, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI _ZNK3sce16CommonDialogUtil6Client13getFinishDataEPvm() {
    LOG_ERROR(Lib_CommonDlg, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI _ZNK3sce16CommonDialogUtil6Client14getClientStateEv() {
    LOG_ERROR(Lib_CommonDlg, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI _ZNK3sce16CommonDialogUtil6Client19isInitializedStatusEv() {
    LOG_ERROR(Lib_CommonDlg, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI _ZNK3sce16CommonDialogUtil6Client8getAppIdEv() {
    LOG_ERROR(Lib_CommonDlg, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI _ZNK3sce16CommonDialogUtil6Client8isFinishEv() {
    LOG_ERROR(Lib_CommonDlg, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI _ZNK3sce16CommonDialogUtil6Client9getResultEv() {
    LOG_ERROR(Lib_CommonDlg, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI _ZTVN3sce16CommonDialogUtil6ClientE() {
    LOG_ERROR(Lib_CommonDlg, "(STUBBED) called");
    return ORBIS_OK;
}

Error PS4_SYSV_ABI sceCommonDialogInitialize() {
    if (g_isInitialized) {
        LOG_INFO(Lib_CommonDlg, "already initialized");
        return Error::ALREADY_SYSTEM_INITIALIZED;
    }
    LOG_DEBUG(Lib_CommonDlg, "initialized");
    g_isInitialized = true;
    return Error::OK;
}

bool PS4_SYSV_ABI sceCommonDialogIsUsed() {
    LOG_TRACE(Lib_CommonDlg, "called");
    return g_isUsed;
}

int PS4_SYSV_ABI Func_0FF577E4E8457883() {
    LOG_ERROR(Lib_CommonDlg, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI Func_41716C2CE379416C() {
    LOG_ERROR(Lib_CommonDlg, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI Func_483A427D8F6E0748() {
    LOG_ERROR(Lib_CommonDlg, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI Func_6944B83E02727BDF() {
    LOG_ERROR(Lib_CommonDlg, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI Func_69F2DD23A8B4950C() {
    LOG_ERROR(Lib_CommonDlg, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI Func_9954673DEAC170AD() {
    LOG_ERROR(Lib_CommonDlg, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI Func_A7D4D3AB86CB7455() {
    LOG_ERROR(Lib_CommonDlg, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI Func_ADE4C51256B8350C() {
    LOG_ERROR(Lib_CommonDlg, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI Func_B71349CF15FACAB0() {
    LOG_ERROR(Lib_CommonDlg, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI Func_CB18E00EFA946C64() {
    LOG_ERROR(Lib_CommonDlg, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI Func_F2AEE270605622B0() {
    LOG_ERROR(Lib_CommonDlg, "(STUBBED) called");
    return ORBIS_OK;
}

void RegisterLib(HleModuleDefinition& module) {
    auto& lib = module.AddLibrary("libSceCommonDialog", 1, "libSceCommonDialog");
    lib.Export<&_ZN3sce16CommonDialogUtil12getSelfAppIdEv>("2RdicdHhtGA");
    lib.Export<&_ZN3sce16CommonDialogUtil6Client11closeModuleEv>("I+tdxsCap08");
    lib.Export<&_ZN3sce16CommonDialogUtil6Client11updateStateEv>("v4+gzuTkv6k");
    lib.Export<&_ZN3sce16CommonDialogUtil6Client15launchCmnDialogEv>("CwCzG0nnLg8");
    lib.Export<&_ZN3sce16CommonDialogUtil6ClientD0Ev>("Ib1SMmbr07k");
    lib.Export<&_ZN3sce16CommonDialogUtil6ClientD1Ev>("6TIMpGvsrC4");
    lib.Export<&_ZN3sce16CommonDialogUtil6ClientD2Ev>("+UyKxWAnqIU");
    lib.Export<&_ZNK3sce16CommonDialogUtil6Client10isCloseReqEv>("bUCx72-9f0g");
    lib.Export<&_ZNK3sce16CommonDialogUtil6Client13getFinishDataEPvm>("xZtXq554Lbg");
    lib.Export<&_ZNK3sce16CommonDialogUtil6Client14getClientStateEv>("C-EZ3PkhibQ");
    lib.Export<&_ZNK3sce16CommonDialogUtil6Client19isInitializedStatusEv>("70niEKUAnZ0");
    lib.Export<&_ZNK3sce16CommonDialogUtil6Client8getAppIdEv>("mdJgdwoM0Mo");
    lib.Export<&_ZNK3sce16CommonDialogUtil6Client8isFinishEv>("87GekE1nowg");
    lib.Export<&_ZNK3sce16CommonDialogUtil6Client9getResultEv>("6ljeTSi+fjs");
    lib.Export<&_ZTVN3sce16CommonDialogUtil6ClientE>("W2MzrWix2mM");
    lib.Export<&sceCommonDialogInitialize>("uoUpLGNkygk");
    lib.Export<&sceCommonDialogIsUsed>("BQ3tey0JmQM");
    lib.Export<&Func_0FF577E4E8457883>("D-V35OhFeIM");
    lib.Export<&Func_41716C2CE379416C>("QXFsLON5QWw");
    lib.Export<&Func_483A427D8F6E0748>("SDpCfY9uB0g");
    lib.Export<&Func_6944B83E02727BDF>("aUS4PgJye98");
    lib.Export<&Func_69F2DD23A8B4950C>("afLdI6i0lQw");
    lib.Export<&Func_9954673DEAC170AD>("mVRnPerBcK0");
    lib.Export<&Func_A7D4D3AB86CB7455>("p9TTq4bLdFU");
    lib.Export<&Func_ADE4C51256B8350C>("reTFEla4NQw");
    lib.Export<&Func_B71349CF15FACAB0>("txNJzxX6yrA");
    lib.Export<&Func_CB18E00EFA946C64>("yxjgDvqUbGQ");
    lib.Export<&Func_F2AEE270605622B0>("8q7icGBWIrA");
};

} // namespace Libraries::CommonDialog
