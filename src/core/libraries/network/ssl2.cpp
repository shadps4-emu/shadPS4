// SPDX-FileCopyrightText: Copyright 2024-2027 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "common/logging.h"
#include "core/libraries/error_codes.h"
#include "core/libraries/libs.h"
#include "core/libraries/network/ssl2.h"
#include "core/libraries/network/ssl2_error.h"

namespace Libraries::Ssl2 {

int PS4_SYSV_ABI CA_MGMT_extractKeyBlobEx() {
    LOG_ERROR(Lib_Ssl2, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI CA_MGMT_extractPublicKeyInfo() {
    LOG_ERROR(Lib_Ssl2, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI CA_MGMT_freeKeyBlob() {
    LOG_ERROR(Lib_Ssl2, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI CRYPTO_initAsymmetricKey() {
    LOG_ERROR(Lib_Ssl2, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI CRYPTO_uninitAsymmetricKey() {
    LOG_ERROR(Lib_Ssl2, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI RSA_verifySignature() {
    LOG_ERROR(Lib_Ssl2, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSslCheckRecvPending() {
    LOG_ERROR(Lib_Ssl2, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSslClose() {
    LOG_ERROR(Lib_Ssl2, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSslConnect() {
    LOG_ERROR(Lib_Ssl2, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSslCreateConnection() {
    LOG_ERROR(Lib_Ssl2, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSslCreateSslConnection() {
    LOG_ERROR(Lib_Ssl2, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSslDeleteConnection() {
    LOG_ERROR(Lib_Ssl2, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSslDeleteSslConnection() {
    LOG_ERROR(Lib_Ssl2, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSslDisableOption() {
    LOG_ERROR(Lib_Ssl2, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSslDisableOptionInternal() {
    LOG_ERROR(Lib_Ssl2, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSslDisableOptionInternalInsecure() {
    LOG_ERROR(Lib_Ssl2, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSslDisableVerifyOption() {
    LOG_ERROR(Lib_Ssl2, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSslEnableOption() {
    LOG_ERROR(Lib_Ssl2, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSslEnableOptionInternal() {
    LOG_ERROR(Lib_Ssl2, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSslEnableVerifyOption() {
    LOG_ERROR(Lib_Ssl2, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSslFreeCaCerts(s32 ssl_ctx_id, OrbisSslCaCerts* certs) {
    LOG_ERROR(Lib_Ssl2, "(DUMMY) called");
    if (certs == nullptr) {
        return ORBIS_SSL_ERROR_INVALID_VALUE;
    }
    if (certs->certs != nullptr) {
        for (s32 data = 0; data < certs->num; data++) {
            free(certs->certs[data].ptr);
        }
        delete (certs->certs);
    }

    // delete (certs->pool);
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSslFreeCaList() {
    LOG_ERROR(Lib_Ssl2, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSslFreeSslCertName() {
    LOG_ERROR(Lib_Ssl2, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSslGetAlpnSelected() {
    LOG_ERROR(Lib_Ssl2, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSslGetCaCerts(s32 ssl_ctx_id, OrbisSslCaCerts* certs) {
    LOG_ERROR(Lib_Ssl2, "(DUMMY) called");
    if (certs == nullptr) {
        return ORBIS_SSL_ERROR_INVALID_VALUE;
    }
    // Allocate a buffer to store dummy data in.
    const char* dummy_data = "dummy";
    u64 dummy_length = strlen(dummy_data) + 1;
    char* data = static_cast<char*>(malloc(dummy_length));
    strncpy(data, dummy_data, dummy_length);
    certs->certs = new OrbisSslData{data, dummy_length};
    certs->num = 1;
    certs->pool = nullptr;
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSslGetCaList() {
    LOG_ERROR(Lib_Ssl2, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSslGetFingerprint() {
    LOG_ERROR(Lib_Ssl2, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSslGetIssuerName() {
    LOG_ERROR(Lib_Ssl2, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSslGetMemoryPoolStats() {
    LOG_ERROR(Lib_Ssl2, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSslGetNameEntryCount() {
    LOG_ERROR(Lib_Ssl2, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSslGetNameEntryInfo() {
    LOG_ERROR(Lib_Ssl2, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSslGetNanoSSLModuleId() {
    LOG_ERROR(Lib_Ssl2, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSslGetNotAfter() {
    LOG_ERROR(Lib_Ssl2, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSslGetNotBefore() {
    LOG_ERROR(Lib_Ssl2, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSslGetPeerCert() {
    LOG_ERROR(Lib_Ssl2, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSslGetPem() {
    LOG_ERROR(Lib_Ssl2, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSslGetSerialNumber() {
    LOG_ERROR(Lib_Ssl2, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSslGetSslError() {
    LOG_ERROR(Lib_Ssl2, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSslGetSubjectName() {
    LOG_ERROR(Lib_Ssl2, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSslInit(std::size_t poolSize) {
    LOG_ERROR(Lib_Ssl2, "(DUMMY) called poolSize = {}", poolSize);
    // return a value >1
    static int id = 0;
    return ++id;
}

int PS4_SYSV_ABI sceSslLoadCert() {
    LOG_ERROR(Lib_Ssl2, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSslLoadRootCACert() {
    LOG_ERROR(Lib_Ssl2, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSslRead() {
    LOG_ERROR(Lib_Ssl2, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSslRecv() {
    LOG_ERROR(Lib_Ssl2, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSslReuseConnection() {
    LOG_ERROR(Lib_Ssl2, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSslSend() {
    LOG_ERROR(Lib_Ssl2, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSslSetAlpn() {
    LOG_ERROR(Lib_Ssl2, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSslSetMinSslVersion() {
    LOG_ERROR(Lib_Ssl2, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSslSetSslVersion() {
    LOG_ERROR(Lib_Ssl2, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSslSetVerifyCallback() {
    LOG_ERROR(Lib_Ssl2, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSslTerm() {
    LOG_ERROR(Lib_Ssl2, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSslUnloadCert() {
    LOG_ERROR(Lib_Ssl2, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSslWrite() {
    LOG_ERROR(Lib_Ssl2, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI VLONG_freeVlongQueue() {
    LOG_ERROR(Lib_Ssl2, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI Func_22E76E60BC0587D7() {
    LOG_ERROR(Lib_Ssl2, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI Func_28F8791A771D39C7() {
    LOG_ERROR(Lib_Ssl2, "(STUBBED) called");
    return ORBIS_OK;
}

void RegisterLib(HleModuleDefinition& module) {
    auto& lib = module.AddLibrary("libSceSsl", 1, "libSceSsl");
    lib.Export<&CA_MGMT_extractKeyBlobEx>("Md+HYkCBZB4");
    lib.Export<&CA_MGMT_extractPublicKeyInfo>("9bKYzKP6kYU");
    lib.Export<&CA_MGMT_freeKeyBlob>("ipLIammTj2Q");
    lib.Export<&CRYPTO_initAsymmetricKey>("PRWr3-ytpdg");
    lib.Export<&CRYPTO_uninitAsymmetricKey>("cW7VCIMCh9A");
    lib.Export<&RSA_verifySignature>("pBwtarKd7eg");
    lib.Export<&sceSslCheckRecvPending>("1VM0h1JrUfA");
    lib.Export<&sceSslClose>("viRXSHZYd0c");
    lib.Export<&sceSslConnect>("zXvd6iNyfgc");
    lib.Export<&sceSslCreateConnection>("tuscfitnhEo");
    lib.Export<&sceSslCreateSslConnection>("P14ATpXc4J8");
    lib.Export<&sceSslDeleteConnection>("HJ1n138CQ2g");
    lib.Export<&sceSslDeleteSslConnection>("hwrHV6Pprk4");
    lib.Export<&sceSslDisableOption>("iLKz4+ukLqk");
    lib.Export<&sceSslDisableOptionInternal>("-WqxBRAUVM4");
    lib.Export<&sceSslDisableOptionInternalInsecure>("w1+L-27nYas");
    lib.Export<&sceSslDisableVerifyOption>("PwsHbErG+e8");
    lib.Export<&sceSslEnableOption>("m-zPyAsIpco");
    lib.Export<&sceSslEnableOptionInternal>("g-zCwUKstEQ");
    lib.Export<&sceSslEnableVerifyOption>("po1X86mgHDU");
    lib.Export<&sceSslFreeCaCerts>("qIvLs0gYxi0");
    lib.Export<&sceSslFreeCaList>("+DzXseDVkeI");
    lib.Export<&sceSslFreeSslCertName>("RwXD8grHZHM");
    lib.Export<&sceSslGetAlpnSelected>("4O7+bRkRUe8");
    lib.Export<&sceSslGetCaCerts>("TDfQqO-gMbY");
    lib.Export<&sceSslGetCaList>("qOn+wm28wmA");
    lib.Export<&sceSslGetFingerprint>("brRtwGBu4A8");
    lib.Export<&sceSslGetIssuerName>("7whYpYfHP74");
    lib.Export<&sceSslGetMemoryPoolStats>("-PoIzr3PEk0");
    lib.Export<&sceSslGetNameEntryCount>("R1ePzopYPYM");
    lib.Export<&sceSslGetNameEntryInfo>("7RBSTKGrmDA");
    lib.Export<&sceSslGetNanoSSLModuleId>("AzUipl-DpIw");
    lib.Export<&sceSslGetNotAfter>("xHpt6+2pGYk");
    lib.Export<&sceSslGetNotBefore>("Eo0S65Jy28Q");
    lib.Export<&sceSslGetPeerCert>("-TbZc8pwPNc");
    lib.Export<&sceSslGetPem>("kLB5aGoUJXg");
    lib.Export<&sceSslGetSerialNumber>("DOwXL+FQMEY");
    lib.Export<&sceSslGetSslError>("0XcZknp7-Wc");
    lib.Export<&sceSslGetSubjectName>("dQReuBX9sD8");
    lib.Export<&sceSslInit>("hdpVEUDFW3s");
    lib.Export<&sceSslLoadCert>("Ab7+DH+gYyM");
    lib.Export<&sceSslLoadRootCACert>("3-643mGVFJo");
    lib.Export<&sceSslRead>("jltWpVKtetg");
    lib.Export<&sceSslRecv>("hi0veU3L2pU");
    lib.Export<&sceSslReuseConnection>("50R2xYaYZwE");
    lib.Export<&sceSslSend>("p5bM5PPufFY");
    lib.Export<&sceSslSetAlpn>("TL86glUrmUw");
    lib.Export<&sceSslSetMinSslVersion>("QWSxBzf6lAg");
    lib.Export<&sceSslSetSslVersion>("bKaEtQnoUuQ");
    lib.Export<&sceSslSetVerifyCallback>("E4a-ahM57QQ");
    lib.Export<&sceSslTerm>("0K1yQ6Lv-Yc");
    lib.Export<&sceSslUnloadCert>("UQ+3Qu7v3cA");
    lib.Export<&sceSslWrite>("iNjkt9Poblw");
    lib.Export<&VLONG_freeVlongQueue>("wcVuyTUr5ys");
    lib.Export<&Func_22E76E60BC0587D7>("IuduYLwFh9c");
    lib.Export<&Func_28F8791A771D39C7>("KPh5GncdOcc");
};

} // namespace Libraries::Ssl2