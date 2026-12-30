// SPDX-FileCopyrightText: Copyright 2024 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#ifdef CPPHTTPLIB_OPENSSL_SUPPORT
#include <openssl/bio.h>
#include <openssl/evp.h>
#include <openssl/objects.h>
#include <openssl/pem.h>
#include <openssl/x509.h>
#endif

#include <cstring>
#include <ctime>
#include <string_view>
#include <fmt/format.h>
#include "common/logging/log.h"
#include "core/libraries/error_codes.h"
#include "core/libraries/libs.h"
#include "core/libraries/network/ssl.h"
#include "core/libraries/network/ssl2_error.h"

namespace Libraries::Ssl {

int PS4_SYSV_ABI CA_MGMT_allocCertDistinguishedName() {
    LOG_ERROR(Lib_Ssl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI CA_MGMT_certDistinguishedNameCompare() {
    LOG_ERROR(Lib_Ssl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI CA_MGMT_convertKeyBlobToPKCS8Key() {
    LOG_ERROR(Lib_Ssl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI CA_MGMT_convertKeyDER() {
    LOG_ERROR(Lib_Ssl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI CA_MGMT_convertKeyPEM() {
    LOG_ERROR(Lib_Ssl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI CA_MGMT_convertPKCS8KeyToKeyBlob() {
    LOG_ERROR(Lib_Ssl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI CA_MGMT_convertProtectedPKCS8KeyToKeyBlob() {
    LOG_ERROR(Lib_Ssl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI CA_MGMT_decodeCertificate() {
    LOG_ERROR(Lib_Ssl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI CA_MGMT_enumAltName() {
    LOG_ERROR(Lib_Ssl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI CA_MGMT_enumCrl() {
    LOG_ERROR(Lib_Ssl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI CA_MGMT_extractAllCertDistinguishedName() {
    LOG_ERROR(Lib_Ssl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI CA_MGMT_extractBasicConstraint() {
    LOG_ERROR(Lib_Ssl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI CA_MGMT_extractCertASN1Name() {
    LOG_ERROR(Lib_Ssl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI CA_MGMT_extractCertTimes() {
    LOG_ERROR(Lib_Ssl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI CA_MGMT_extractKeyBlobEx() {
    LOG_ERROR(Lib_Ssl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI CA_MGMT_extractKeyBlobTypeEx() {
    LOG_ERROR(Lib_Ssl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI CA_MGMT_extractPublicKeyInfo() {
    LOG_ERROR(Lib_Ssl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI CA_MGMT_extractSerialNum() {
    LOG_ERROR(Lib_Ssl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI CA_MGMT_extractSignature() {
    LOG_ERROR(Lib_Ssl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI CA_MGMT_free() {
    LOG_ERROR(Lib_Ssl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI CA_MGMT_freeCertDistinguishedName() {
    LOG_ERROR(Lib_Ssl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI CA_MGMT_freeCertDistinguishedNameOnStack() {
    LOG_ERROR(Lib_Ssl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI CA_MGMT_freeCertificate() {
    LOG_ERROR(Lib_Ssl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI CA_MGMT_freeKeyBlob() {
    LOG_ERROR(Lib_Ssl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI CA_MGMT_freeSearchDetails() {
    LOG_ERROR(Lib_Ssl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI CA_MGMT_getCertSignAlgoType() {
    LOG_ERROR(Lib_Ssl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI CA_MGMT_keyBlobToDER() {
    LOG_ERROR(Lib_Ssl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI CA_MGMT_keyBlobToPEM() {
    LOG_ERROR(Lib_Ssl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI CA_MGMT_makeKeyBlobEx() {
    LOG_ERROR(Lib_Ssl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI CA_MGMT_rawVerifyOID() {
    LOG_ERROR(Lib_Ssl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI CA_MGMT_reorderChain() {
    LOG_ERROR(Lib_Ssl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI CA_MGMT_returnCertificatePrints() {
    LOG_ERROR(Lib_Ssl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI CA_MGMT_verifyCertWithKeyBlob() {
    LOG_ERROR(Lib_Ssl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI CA_MGMT_verifySignature() {
    LOG_ERROR(Lib_Ssl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI CERT_checkCertificateIssuer() {
    LOG_ERROR(Lib_Ssl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI CERT_checkCertificateIssuer2() {
    LOG_ERROR(Lib_Ssl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI CERT_checkCertificateIssuerSerialNumber() {
    LOG_ERROR(Lib_Ssl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI CERT_CompSubjectAltNames() {
    LOG_ERROR(Lib_Ssl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI CERT_CompSubjectAltNames2() {
    LOG_ERROR(Lib_Ssl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI CERT_CompSubjectAltNamesExact() {
    LOG_ERROR(Lib_Ssl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI CERT_CompSubjectCommonName() {
    LOG_ERROR(Lib_Ssl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI CERT_CompSubjectCommonName2() {
    LOG_ERROR(Lib_Ssl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI CERT_ComputeBufferHash() {
    LOG_ERROR(Lib_Ssl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI CERT_decryptRSASignature() {
    LOG_ERROR(Lib_Ssl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI CERT_decryptRSASignatureBuffer() {
    LOG_ERROR(Lib_Ssl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI CERT_enumerateAltName() {
    LOG_ERROR(Lib_Ssl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI CERT_enumerateAltName2() {
    LOG_ERROR(Lib_Ssl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI CERT_enumerateCRL() {
    LOG_ERROR(Lib_Ssl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI CERT_enumerateCRL2() {
    LOG_ERROR(Lib_Ssl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI CERT_enumerateCRLAux() {
    LOG_ERROR(Lib_Ssl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI CERT_extractAllDistinguishedNames() {
    LOG_ERROR(Lib_Ssl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI CERT_extractDistinguishedNames() {
    LOG_ERROR(Lib_Ssl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI CERT_extractDistinguishedNames2() {
    LOG_ERROR(Lib_Ssl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI CERT_extractDistinguishedNamesFromName() {
    LOG_ERROR(Lib_Ssl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI CERT_extractRSAKey() {
    LOG_ERROR(Lib_Ssl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI CERT_extractSerialNum() {
    LOG_ERROR(Lib_Ssl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI CERT_extractSerialNum2() {
    LOG_ERROR(Lib_Ssl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI CERT_extractValidityTime() {
    LOG_ERROR(Lib_Ssl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI CERT_extractValidityTime2() {
    LOG_ERROR(Lib_Ssl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI CERT_getCertExtension() {
    LOG_ERROR(Lib_Ssl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI CERT_getCertificateExtensions() {
    LOG_ERROR(Lib_Ssl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI CERT_getCertificateExtensions2() {
    LOG_ERROR(Lib_Ssl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI CERT_getCertificateIssuerSerialNumber() {
    LOG_ERROR(Lib_Ssl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI CERT_getCertificateIssuerSerialNumber2() {
    LOG_ERROR(Lib_Ssl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI CERT_getCertificateKeyUsage() {
    LOG_ERROR(Lib_Ssl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI CERT_getCertificateKeyUsage2() {
    LOG_ERROR(Lib_Ssl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI CERT_getCertificateSubject() {
    LOG_ERROR(Lib_Ssl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI CERT_getCertificateSubject2() {
    LOG_ERROR(Lib_Ssl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI CERT_getCertSignAlgoType() {
    LOG_ERROR(Lib_Ssl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI CERT_GetCertTime() {
    LOG_ERROR(Lib_Ssl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI CERT_getNumberOfChild() {
    LOG_ERROR(Lib_Ssl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI CERT_getRSASignatureAlgo() {
    LOG_ERROR(Lib_Ssl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI CERT_getSignatureItem() {
    LOG_ERROR(Lib_Ssl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI CERT_getSubjectCommonName() {
    LOG_ERROR(Lib_Ssl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI CERT_getSubjectCommonName2() {
    LOG_ERROR(Lib_Ssl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI CERT_isRootCertificate() {
    LOG_ERROR(Lib_Ssl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI CERT_isRootCertificate2() {
    LOG_ERROR(Lib_Ssl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI CERT_rawVerifyOID() {
    LOG_ERROR(Lib_Ssl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI CERT_rawVerifyOID2() {
    LOG_ERROR(Lib_Ssl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI CERT_setKeyFromSubjectPublicKeyInfo() {
    LOG_ERROR(Lib_Ssl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI CERT_setKeyFromSubjectPublicKeyInfoCert() {
    LOG_ERROR(Lib_Ssl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI CERT_STORE_addCertAuthority() {
    LOG_ERROR(Lib_Ssl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI CERT_STORE_addIdentity() {
    LOG_ERROR(Lib_Ssl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI CERT_STORE_addIdentityNakedKey() {
    LOG_ERROR(Lib_Ssl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI CERT_STORE_addIdentityPSK() {
    LOG_ERROR(Lib_Ssl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI CERT_STORE_addIdentityWithCertificateChain() {
    LOG_ERROR(Lib_Ssl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI CERT_STORE_addTrustPoint() {
    LOG_ERROR(Lib_Ssl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI CERT_STORE_createStore() {
    LOG_ERROR(Lib_Ssl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI CERT_STORE_findCertBySubject() {
    LOG_ERROR(Lib_Ssl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI CERT_STORE_findIdentityByTypeFirst() {
    LOG_ERROR(Lib_Ssl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI CERT_STORE_findIdentityByTypeNext() {
    LOG_ERROR(Lib_Ssl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI CERT_STORE_findIdentityCertChainFirst() {
    LOG_ERROR(Lib_Ssl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI CERT_STORE_findIdentityCertChainNext() {
    LOG_ERROR(Lib_Ssl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI CERT_STORE_findPskByIdentity() {
    LOG_ERROR(Lib_Ssl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI CERT_STORE_releaseStore() {
    LOG_ERROR(Lib_Ssl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI CERT_STORE_traversePskListHead() {
    LOG_ERROR(Lib_Ssl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI CERT_STORE_traversePskListNext() {
    LOG_ERROR(Lib_Ssl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI CERT_validateCertificate() {
    LOG_ERROR(Lib_Ssl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI CERT_validateCertificateWithConf() {
    LOG_ERROR(Lib_Ssl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI CERT_VerifyCertificatePolicies() {
    LOG_ERROR(Lib_Ssl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI CERT_VerifyCertificatePolicies2() {
    LOG_ERROR(Lib_Ssl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI CERT_verifySignature() {
    LOG_ERROR(Lib_Ssl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI CERT_VerifyValidityTime() {
    LOG_ERROR(Lib_Ssl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI CERT_VerifyValidityTime2() {
    LOG_ERROR(Lib_Ssl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI CERT_VerifyValidityTimeWithConf() {
    LOG_ERROR(Lib_Ssl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI CRYPTO_initAsymmetricKey() {
    LOG_ERROR(Lib_Ssl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI CRYPTO_uninitAsymmetricKey() {
    LOG_ERROR(Lib_Ssl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI GC_createInstanceIDs() {
    LOG_ERROR(Lib_Ssl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI getCertSigAlgo() {
    LOG_ERROR(Lib_Ssl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI MOCANA_freeMocana() {
    LOG_ERROR(Lib_Ssl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI MOCANA_initMocana() {
    LOG_ERROR(Lib_Ssl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI RSA_verifySignature() {
    LOG_ERROR(Lib_Ssl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSslCheckRecvPending() {
    LOG_ERROR(Lib_Ssl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSslClose() {
    LOG_ERROR(Lib_Ssl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSslConnect() {
    LOG_ERROR(Lib_Ssl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSslCreateSslConnection() {
    LOG_ERROR(Lib_Ssl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSslDeleteSslConnection() {
    LOG_ERROR(Lib_Ssl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSslDisableOption() {
    LOG_ERROR(Lib_Ssl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSslDisableOptionInternal() {
    LOG_ERROR(Lib_Ssl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSslDisableOptionInternalInsecure() {
    LOG_ERROR(Lib_Ssl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSslEnableOption() {
    LOG_ERROR(Lib_Ssl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSslEnableOptionInternal() {
    LOG_ERROR(Lib_Ssl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSslFreeCaCerts() {
    LOG_ERROR(Lib_Ssl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSslFreeCaList() {
    LOG_ERROR(Lib_Ssl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSslFreeSslCertName(s32 ssl_id, void* cert_name) {
    LOG_DEBUG(Lib_Ssl, "called ssl_id={}, cert_name={}", ssl_id, fmt::ptr(cert_name));
    if (!cert_name) {
        return ORBIS_SSL_ERROR_INVALID_VALUE;
    }
#ifdef CPPHTTPLIB_OPENSSL_SUPPORT
    X509_NAME_free(static_cast<X509_NAME*>(cert_name));
    return ORBIS_OK;
#else
    return ORBIS_SSL_ERROR_INVALID_VALUE;
#endif
}

struct OrbisSslCaCerts {
    void* certs;
    u64 num;
    void* pool;
};

int PS4_SYSV_ABI sceSslGetCaCerts(int sslCtxId, OrbisSslCaCerts* certs) {
    LOG_ERROR(Lib_Ssl, "(STUBBED) called");
    certs->certs = nullptr;
    certs->num = 0;
    certs->pool = nullptr;
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSslGetCaList() {
    LOG_ERROR(Lib_Ssl, "(STUBBED) called");
    return ORBIS_OK;
}

void* PS4_SYSV_ABI sceSslGetIssuerName(s32 ssl_id, void* cert) {
    LOG_DEBUG(Lib_Ssl, "called ssl_id={}, cert={}", ssl_id, fmt::ptr(cert));
    if (!cert) {
        return nullptr;
    }
#ifdef CPPHTTPLIB_OPENSSL_SUPPORT
    return X509_NAME_dup(X509_get_issuer_name(static_cast<X509*>(cert)));
#else
    return nullptr;
#endif
}

int PS4_SYSV_ABI sceSslGetMemoryPoolStats() {
    LOG_ERROR(Lib_Ssl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSslGetNameEntryCount(s32 ssl_id, void* cert_name) {
    LOG_DEBUG(Lib_Ssl, "called ssl_id={}, cert_name={}", ssl_id, fmt::ptr(cert_name));
    if (!cert_name) {
        return ORBIS_SSL_ERROR_INVALID_VALUE;
    }
#ifdef CPPHTTPLIB_OPENSSL_SUPPORT
    return X509_NAME_entry_count(static_cast<X509_NAME*>(cert_name));
#else
    return ORBIS_SSL_ERROR_INVALID_VALUE;
#endif
}

int PS4_SYSV_ABI sceSslGetNameEntryInfo(s32 ssl_id, void* cert_name, s32 entry_num, char* oid_name,
                                        u64 max_oid_len, char* value, u64 max_val_len,
                                        u64* val_len) {
    LOG_DEBUG(Lib_Ssl, "called ssl_id={}, cert_name={}, entry_num={}", ssl_id, fmt::ptr(cert_name),
              entry_num);
    if (!cert_name || entry_num < 0) {
        return ORBIS_SSL_ERROR_INVALID_VALUE;
    }
#ifdef CPPHTTPLIB_OPENSSL_SUPPORT
    auto* name = static_cast<X509_NAME*>(cert_name);
    if (entry_num >= X509_NAME_entry_count(name)) {
        return ORBIS_SSL_ERROR_INVALID_VALUE;
    }
    const X509_NAME_ENTRY* entry = X509_NAME_get_entry(name, entry_num);
    if (!entry) {
        return ORBIS_SSL_ERROR_INVALID_VALUE;
    }
    const ASN1_OBJECT* obj = X509_NAME_ENTRY_get_object(entry);
    const int nid = OBJ_obj2nid(obj);
    std::string_view oid_sv;
    char oid_buf[128]{};
    switch (nid) {
    case NID_commonName:
        oid_sv = "commonName";
        break;
    case NID_countryName:
        oid_sv = "countryName";
        break;
    case NID_stateOrProvinceName:
        oid_sv = "stateOrProvinceName";
        break;
    case NID_localityName:
        oid_sv = "localityName";
        break;
    case NID_organizationName:
        oid_sv = "organizationName";
        break;
    case NID_organizationalUnitName:
        oid_sv = "organizationalUnitName";
        break;
    case NID_pkcs9_emailAddress:
        oid_sv = "pkcs9_emailAddress";
        break;
    default: {
        const char* ln = (nid != NID_undef) ? OBJ_nid2ln(nid) : nullptr;
        if (ln) {
            oid_sv = ln;
        } else {
            const int len = OBJ_obj2txt(oid_buf, sizeof(oid_buf), obj, 1);
            oid_sv = len > 0 ? std::string_view(oid_buf, static_cast<size_t>(len)) : "";
        }
        break;
    }
    }
    if (oid_name) {
        if (max_oid_len < oid_sv.size() + 1) {
            return ORBIS_SSL_ERROR_OUT_OF_SIZE;
        }
        std::memcpy(oid_name, oid_sv.data(), oid_sv.size());
        oid_name[oid_sv.size()] = '\0';
    }

    const ASN1_STRING* str = X509_NAME_ENTRY_get_data(entry);
    unsigned char* utf8 = nullptr;
    const int utf8_len = ASN1_STRING_to_UTF8(&utf8, str);
    if (utf8_len < 0) {
        return ORBIS_SSL_ERROR_INVALID_VALUE;
    }
    if (val_len) {
        *val_len = static_cast<u64>(utf8_len);
    }
    s32 rc = ORBIS_OK;
    if (value) {
        if (max_val_len < static_cast<u64>(utf8_len) + 1) {
            rc = ORBIS_SSL_ERROR_OUT_OF_SIZE;
        } else {
            std::memcpy(value, utf8, static_cast<size_t>(utf8_len));
            value[utf8_len] = '\0';
        }
    }
    OPENSSL_free(utf8);
    return rc;
#else
    return ORBIS_SSL_ERROR_INVALID_VALUE;
#endif
}

int PS4_SYSV_ABI sceSslGetNanoSSLModuleId() {
    LOG_ERROR(Lib_Ssl, "(STUBBED) called");
    return ORBIS_OK;
}

static int Asn1TimeToRtcTick(const void* asn1_time, u64* out_tick) {
    if (!out_tick || !asn1_time) {
        return ORBIS_SSL_ERROR_INVALID_VALUE;
    }
#ifdef CPPHTTPLIB_OPENSSL_SUPPORT
    struct tm t{};
    if (ASN1_TIME_to_tm(static_cast<const ASN1_TIME*>(asn1_time), &t) != 1) {
        return ORBIS_SSL_ERROR_INVALID_VALUE;
    }
#ifdef _WIN32
    const std::time_t unix_sec = ::_mkgmtime(&t);
#else
    const std::time_t unix_sec = ::timegm(&t);
#endif
    if (unix_sec < 0) {
        return ORBIS_SSL_ERROR_INVALID_VALUE;
    }
    *out_tick = static_cast<u64>(unix_sec) * 1000000ULL + 0x00dcbfffeff2bc00ULL;
    return ORBIS_OK;
#else
    return ORBIS_SSL_ERROR_INVALID_VALUE;
#endif
}

int PS4_SYSV_ABI sceSslGetNotAfter(s32 ssl_id, void* cert, u64* tick) {
    LOG_DEBUG(Lib_Ssl, "called ssl_id={}, cert={}", ssl_id, fmt::ptr(cert));
    if (!cert || !tick) {
        return ORBIS_SSL_ERROR_INVALID_VALUE;
    }
#ifdef CPPHTTPLIB_OPENSSL_SUPPORT
    return Asn1TimeToRtcTick(X509_get0_notAfter(static_cast<X509*>(cert)), tick);
#else
    return ORBIS_SSL_ERROR_INVALID_VALUE;
#endif
}

int PS4_SYSV_ABI sceSslGetNotBefore(s32 ssl_id, void* cert, u64* tick) {
    LOG_DEBUG(Lib_Ssl, "called ssl_id={}, cert={}", ssl_id, fmt::ptr(cert));
    if (!cert || !tick) {
        return ORBIS_SSL_ERROR_INVALID_VALUE;
    }
#ifdef CPPHTTPLIB_OPENSSL_SUPPORT
    return Asn1TimeToRtcTick(X509_get0_notBefore(static_cast<X509*>(cert)), tick);
#else
    return ORBIS_SSL_ERROR_INVALID_VALUE;
#endif
}

int PS4_SYSV_ABI sceSslGetPem(s32 ssl_id, void* cert, char* buf, u64* buf_len) {
    LOG_DEBUG(Lib_Ssl, "called ssl_id={}, cert={}", ssl_id, fmt::ptr(cert));
    if (!cert || !buf_len) {
        return ORBIS_SSL_ERROR_INVALID_VALUE;
    }
#ifdef CPPHTTPLIB_OPENSSL_SUPPORT
    BIO* bio = BIO_new(BIO_s_mem());
    if (!bio) {
        return ORBIS_SSL_ERROR_INVALID_VALUE;
    }
    if (PEM_write_bio_X509(bio, static_cast<X509*>(cert)) != 1) {
        BIO_free(bio);
        return ORBIS_SSL_ERROR_INVALID_VALUE;
    }
    BUF_MEM* bptr = nullptr;
    BIO_get_mem_ptr(bio, &bptr);
    const u64 needed = bptr ? static_cast<u64>(bptr->length) + 1 : 1;
    if (!buf) {
        *buf_len = needed;
        BIO_free(bio);
        return ORBIS_OK;
    }
    if (*buf_len < needed) {
        *buf_len = needed;
        BIO_free(bio);
        return ORBIS_SSL_ERROR_OUT_OF_SIZE;
    }
    if (bptr && bptr->length > 0) {
        std::memcpy(buf, bptr->data, bptr->length);
    }
    buf[needed - 1] = '\0';
    *buf_len = needed;
    BIO_free(bio);
    return ORBIS_OK;
#else
    return ORBIS_SSL_ERROR_INVALID_VALUE;
#endif
}

int PS4_SYSV_ABI sceSslGetSerialNumber(s32 ssl_id, void* cert, u8* sbo_data, u64* sbo_len) {
    LOG_DEBUG(Lib_Ssl, "called ssl_id={}, cert={}", ssl_id, fmt::ptr(cert));
    if (!cert || !sbo_len) {
        return ORBIS_SSL_ERROR_INVALID_VALUE;
    }
#ifdef CPPHTTPLIB_OPENSSL_SUPPORT
    const ASN1_INTEGER* serial = X509_get0_serialNumber(static_cast<X509*>(cert));
    if (!serial) {
        return ORBIS_SSL_ERROR_INVALID_VALUE;
    }
    const u64 len = static_cast<u64>(serial->length);
    if (!sbo_data) {
        *sbo_len = len;
        return ORBIS_OK;
    }
    if (*sbo_len < len) {
        *sbo_len = len;
        return ORBIS_SSL_ERROR_OUT_OF_SIZE;
    }
    if (len > 0) {
        std::memcpy(sbo_data, serial->data, len);
    }
    *sbo_len = len;
    return ORBIS_OK;
#else
    return ORBIS_SSL_ERROR_INVALID_VALUE;
#endif
}

int PS4_SYSV_ABI sceSslGetSslError() {
    LOG_ERROR(Lib_Ssl, "(STUBBED) called");
    return ORBIS_OK;
}

void* PS4_SYSV_ABI sceSslGetSubjectName(s32 ssl_id, void* cert) {
    LOG_DEBUG(Lib_Ssl, "called ssl_id={}, cert={}", ssl_id, fmt::ptr(cert));
    if (!cert) {
        return nullptr;
    }
#ifdef CPPHTTPLIB_OPENSSL_SUPPORT
    return X509_NAME_dup(X509_get_subject_name(static_cast<X509*>(cert)));
#else
    return nullptr;
#endif
}

int PS4_SYSV_ABI sceSslInit(std::size_t poolSize) {
    LOG_ERROR(Lib_Ssl, "(DUMMY) called poolSize = {}", poolSize);
    // return a value >1
    static int id = 0;
    return ++id;
}

int PS4_SYSV_ABI sceSslLoadCert() {
    LOG_ERROR(Lib_Ssl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSslLoadRootCACert() {
    LOG_ERROR(Lib_Ssl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSslRecv() {
    LOG_ERROR(Lib_Ssl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSslReuseConnection() {
    LOG_ERROR(Lib_Ssl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSslSend() {
    LOG_ERROR(Lib_Ssl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSslSetMinSslVersion() {
    LOG_ERROR(Lib_Ssl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSslSetSslVersion() {
    LOG_ERROR(Lib_Ssl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSslSetVerifyCallback() {
    LOG_ERROR(Lib_Ssl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSslShowMemoryStat() {
    LOG_ERROR(Lib_Ssl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSslTerm() {
    LOG_ERROR(Lib_Ssl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSslUnloadCert() {
    LOG_ERROR(Lib_Ssl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI SSL_acceptConnection() {
    LOG_ERROR(Lib_Ssl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI SSL_acceptConnectionCommon() {
    LOG_ERROR(Lib_Ssl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI SSL_assignCertificateStore() {
    LOG_ERROR(Lib_Ssl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI SSL_ASYNC_acceptConnection() {
    LOG_ERROR(Lib_Ssl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI SSL_ASYNC_closeConnection() {
    LOG_ERROR(Lib_Ssl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI SSL_ASYNC_connect() {
    LOG_ERROR(Lib_Ssl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI SSL_ASYNC_connectCommon() {
    LOG_ERROR(Lib_Ssl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI SSL_ASYNC_getRecvBuffer() {
    LOG_ERROR(Lib_Ssl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI SSL_ASYNC_getSendBuffer() {
    LOG_ERROR(Lib_Ssl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI SSL_ASYNC_init() {
    LOG_ERROR(Lib_Ssl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI SSL_ASYNC_initServer() {
    LOG_ERROR(Lib_Ssl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI SSL_ASYNC_recvMessage() {
    LOG_ERROR(Lib_Ssl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI SSL_ASYNC_recvMessage2() {
    LOG_ERROR(Lib_Ssl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI SSL_ASYNC_sendMessage() {
    LOG_ERROR(Lib_Ssl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI SSL_ASYNC_sendMessagePending() {
    LOG_ERROR(Lib_Ssl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI SSL_ASYNC_start() {
    LOG_ERROR(Lib_Ssl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI SSL_closeConnection() {
    LOG_ERROR(Lib_Ssl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI SSL_connect() {
    LOG_ERROR(Lib_Ssl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI SSL_connectWithCfgParam() {
    LOG_ERROR(Lib_Ssl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI SSL_enableCiphers() {
    LOG_ERROR(Lib_Ssl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI SSL_findConnectionInstance() {
    LOG_ERROR(Lib_Ssl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI SSL_getCipherInfo() {
    LOG_ERROR(Lib_Ssl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI SSL_getClientRandom() {
    LOG_ERROR(Lib_Ssl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI SSL_getClientSessionInfo() {
    LOG_ERROR(Lib_Ssl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI SSL_getCookie() {
    LOG_ERROR(Lib_Ssl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI SSL_getNextSessionId() {
    LOG_ERROR(Lib_Ssl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI SSL_getServerRandom() {
    LOG_ERROR(Lib_Ssl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI SSL_getSessionCache() {
    LOG_ERROR(Lib_Ssl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI SSL_getSessionFlags() {
    LOG_ERROR(Lib_Ssl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI SSL_getSessionInfo() {
    LOG_ERROR(Lib_Ssl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI SSL_getSessionStatus() {
    LOG_ERROR(Lib_Ssl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI SSL_getSocketId() {
    LOG_ERROR(Lib_Ssl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI SSL_getSSLTLSVersion() {
    LOG_ERROR(Lib_Ssl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI SSL_init() {
    LOG_ERROR(Lib_Ssl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI SSL_initiateRehandshake() {
    LOG_ERROR(Lib_Ssl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI SSL_initServerCert() {
    LOG_ERROR(Lib_Ssl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI SSL_ioctl() {
    LOG_ERROR(Lib_Ssl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI SSL_isSessionSSL() {
    LOG_ERROR(Lib_Ssl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI SSL_lockSessionCacheMutex() {
    LOG_ERROR(Lib_Ssl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI SSL_lookupAlert() {
    LOG_ERROR(Lib_Ssl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI SSL_negotiateConnection() {
    LOG_ERROR(Lib_Ssl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI SSL_recv() {
    LOG_ERROR(Lib_Ssl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI SSL_recvPending() {
    LOG_ERROR(Lib_Ssl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI SSL_releaseTables() {
    LOG_ERROR(Lib_Ssl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI SSL_retrieveServerNameList() {
    LOG_ERROR(Lib_Ssl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI SSL_rngFun() {
    LOG_ERROR(Lib_Ssl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI SSL_send() {
    LOG_ERROR(Lib_Ssl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI SSL_sendAlert() {
    LOG_ERROR(Lib_Ssl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI SSL_sendPending() {
    LOG_ERROR(Lib_Ssl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI SSL_setCookie() {
    LOG_ERROR(Lib_Ssl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI SSL_setServerCert() {
    LOG_ERROR(Lib_Ssl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI SSL_setServerNameList() {
    LOG_ERROR(Lib_Ssl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI SSL_setSessionFlags() {
    LOG_ERROR(Lib_Ssl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI SSL_shutdown() {
    LOG_ERROR(Lib_Ssl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI SSL_sslSettings() {
    LOG_ERROR(Lib_Ssl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI SSL_validateCertParam() {
    LOG_ERROR(Lib_Ssl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI VLONG_freeVlongQueue() {
    LOG_ERROR(Lib_Ssl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI Func_22E76E60BC0587D7() {
    LOG_ERROR(Lib_Ssl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI Func_28F8791A771D39C7() {
    LOG_ERROR(Lib_Ssl, "(STUBBED) called");
    return ORBIS_OK;
}

void RegisterLib(HleModuleDefinition& module) {
    auto& lib = module.AddLibrary("libSceSsl", 1, "libSceSsl");
    lib.Export<&CA_MGMT_allocCertDistinguishedName>("Pgt0gg14ewU");
    lib.Export<&CA_MGMT_certDistinguishedNameCompare>("wJ5jCpkCv-c");
    lib.Export<&CA_MGMT_convertKeyBlobToPKCS8Key>("Vc2tb-mWu78");
    lib.Export<&CA_MGMT_convertKeyDER>("IizpdlgPdpU");
    lib.Export<&CA_MGMT_convertKeyPEM>("Y-5sBnpVclY");
    lib.Export<&CA_MGMT_convertPKCS8KeyToKeyBlob>("jb6LuBv9weg");
    lib.Export<&CA_MGMT_convertProtectedPKCS8KeyToKeyBlob>("ExsvtKwhWoM");
    lib.Export<&CA_MGMT_decodeCertificate>("AvoadUUK03A");
    lib.Export<&CA_MGMT_enumAltName>("S0DCFBqmhQY");
    lib.Export<&CA_MGMT_enumCrl>("Xt+SprLPiVQ");
    lib.Export<&CA_MGMT_extractAllCertDistinguishedName>("4HzS6Vkd-uU");
    lib.Export<&CA_MGMT_extractBasicConstraint>("W80mmhRKtH8");
    lib.Export<&CA_MGMT_extractCertASN1Name>("7+F9pr5g26Q");
    lib.Export<&CA_MGMT_extractCertTimes>("KsvuhF--f6k");
    lib.Export<&CA_MGMT_extractKeyBlobEx>("Md+HYkCBZB4");
    lib.Export<&CA_MGMT_extractKeyBlobTypeEx>("rFiChDgHkGQ");
    lib.Export<&CA_MGMT_extractPublicKeyInfo>("9bKYzKP6kYU");
    lib.Export<&CA_MGMT_extractSerialNum>("xXCqbDBx6mA");
    lib.Export<&CA_MGMT_extractSignature>("xakUpzS9qv0");
    lib.Export<&CA_MGMT_free>("m7EXDQRv7NU");
    lib.Export<&CA_MGMT_freeCertDistinguishedName>("64t1HKepy1Q");
    lib.Export<&CA_MGMT_freeCertDistinguishedNameOnStack>("d7AAqdK2IDo");
    lib.Export<&CA_MGMT_freeCertificate>("PysF6pUcK-o");
    lib.Export<&CA_MGMT_freeKeyBlob>("ipLIammTj2Q");
    lib.Export<&CA_MGMT_freeSearchDetails>("C05CUtDViqU");
    lib.Export<&CA_MGMT_getCertSignAlgoType>("tq511UiaNlE");
    lib.Export<&CA_MGMT_keyBlobToDER>("1e46hRscIE8");
    lib.Export<&CA_MGMT_keyBlobToPEM>("5U2j47T1l70");
    lib.Export<&CA_MGMT_makeKeyBlobEx>("+oCOy8+4at8");
    lib.Export<&CA_MGMT_rawVerifyOID>("YMbRl6PNq5U");
    lib.Export<&CA_MGMT_reorderChain>("O+JTn8Dwan8");
    lib.Export<&CA_MGMT_returnCertificatePrints>("he6CvWiX3iM");
    lib.Export<&CA_MGMT_verifyCertWithKeyBlob>("w5ZBRGN1lzY");
    lib.Export<&CA_MGMT_verifySignature>("5e5rj-coUv8");
    lib.Export<&CERT_checkCertificateIssuer>("6nH53ruuckc");
    lib.Export<&CERT_checkCertificateIssuer2>("MB3EExhoaJQ");
    lib.Export<&CERT_checkCertificateIssuerSerialNumber>("sDUV9VsqJD8");
    lib.Export<&CERT_CompSubjectAltNames>("FXCfp5CwcPk");
    lib.Export<&CERT_CompSubjectAltNames2>("szJ8gsZdoHE");
    lib.Export<&CERT_CompSubjectAltNamesExact>("1aewkTBcGEY");
    lib.Export<&CERT_CompSubjectCommonName>("gdWmmelQC1k");
    lib.Export<&CERT_CompSubjectCommonName2>("6Z-n6acrhTs");
    lib.Export<&CERT_ComputeBufferHash>("p12OhhUCGEE");
    lib.Export<&CERT_decryptRSASignature>("5G+Z9vXPWYU");
    lib.Export<&CERT_decryptRSASignatureBuffer>("WZCBPnvf0fw");
    lib.Export<&CERT_enumerateAltName>("AvjnXHAa7G0");
    lib.Export<&CERT_enumerateAltName2>("goUd71Bv0lk");
    lib.Export<&CERT_enumerateCRL>("tf3dP8kVauc");
    lib.Export<&CERT_enumerateCRL2>("noRFMfbcI-g");
    lib.Export<&CERT_enumerateCRLAux>("Xy4cdu44Xr0");
    lib.Export<&CERT_extractAllDistinguishedNames>("2FPKT8OxHxo");
    lib.Export<&CERT_extractDistinguishedNames>("xyd+kSAhtSw");
    lib.Export<&CERT_extractDistinguishedNames2>("BQIv6mcPFRM");
    lib.Export<&CERT_extractDistinguishedNamesFromName>("nxcdqUGDgW8");
    lib.Export<&CERT_extractRSAKey>("u82YRvIENeo");
    lib.Export<&CERT_extractSerialNum>("HBWarJFXoCM");
    lib.Export<&CERT_extractSerialNum2>("8Lemumnt1-8");
    lib.Export<&CERT_extractValidityTime>("JhanUiHOg-M");
    lib.Export<&CERT_extractValidityTime2>("6ocfVwswH-E");
    lib.Export<&CERT_getCertExtension>("8FqgR3V7gHs");
    lib.Export<&CERT_getCertificateExtensions>("sRIARmcXPHE");
    lib.Export<&CERT_getCertificateExtensions2>("ABAA2f3PM8k");
    lib.Export<&CERT_getCertificateIssuerSerialNumber>("CATkBsr20tY");
    lib.Export<&CERT_getCertificateIssuerSerialNumber2>("JpnKObUJsxQ");

    lib.Export<&CERT_getCertificateKeyUsage>("jp75ki1UzRU");
    lib.Export<&CERT_getCertificateKeyUsage2>("prSVrFdvQiU");
    lib.Export<&CERT_getCertificateSubject>("8+UPqcEgsYg");
    lib.Export<&CERT_getCertificateSubject2>("X-rqVhPnKJI");
    lib.Export<&CERT_getCertSignAlgoType>("Pt3o1t+hh1g");
    lib.Export<&CERT_GetCertTime>("oNJNApmHV+M");
    lib.Export<&CERT_getNumberOfChild>("GCPUCV9k1Mg");
    lib.Export<&CERT_getRSASignatureAlgo>("lCB1AE4xSkE");
    lib.Export<&CERT_getSignatureItem>("+7U74Zy7gKg");
    lib.Export<&CERT_getSubjectCommonName>("hOABTkhp6NM");
    lib.Export<&CERT_getSubjectCommonName2>("3CECWZfBTVg");
    lib.Export<&CERT_isRootCertificate>("OP-VhFdtkmo");
    lib.Export<&CERT_isRootCertificate2>("0iwGE4M4DU8");
    lib.Export<&CERT_rawVerifyOID>("pWg3+mTkoTI");
    lib.Export<&CERT_rawVerifyOID2>("HofoEUZ5mOM");
    lib.Export<&CERT_setKeyFromSubjectPublicKeyInfo>("w2lGr-89zLc");
    lib.Export<&CERT_setKeyFromSubjectPublicKeyInfoCert>("OeGeb9Njons");
    lib.Export<&CERT_STORE_addCertAuthority>("N+UDju8zxtE");
    lib.Export<&CERT_STORE_addIdentity>("pIZfvPaYmrs");
    lib.Export<&CERT_STORE_addIdentityNakedKey>("D6QBgLq-nlc");
    lib.Export<&CERT_STORE_addIdentityPSK>("uAHc6pgeFaQ");
    lib.Export<&CERT_STORE_addIdentityWithCertificateChain>("xdxuhUkYalI");
    lib.Export<&CERT_STORE_addTrustPoint>("OcZJcxANLfw");
    lib.Export<&CERT_STORE_createStore>("gu0eRZMqTu8");
    lib.Export<&CERT_STORE_findCertBySubject>("s1tJ1zBkky4");
    lib.Export<&CERT_STORE_findIdentityByTypeFirst>("4aXDehFZLDA");
    lib.Export<&CERT_STORE_findIdentityByTypeNext>("K-g87UhrYQ8");
    lib.Export<&CERT_STORE_findIdentityCertChainFirst>("ULOVCAVPJE4");
    lib.Export<&CERT_STORE_findIdentityCertChainNext>("uS9P+bSWOC0");
    lib.Export<&CERT_STORE_findPskByIdentity>("k3RI-YRkW-M");
    lib.Export<&CERT_STORE_releaseStore>("AloU5nLupdU");
    lib.Export<&CERT_STORE_traversePskListHead>("gAHkf68L6+0");
    lib.Export<&CERT_STORE_traversePskListNext>("w2CtqF+x7og");
    lib.Export<&CERT_validateCertificate>("GTSbNvpE1fQ");
    lib.Export<&CERT_validateCertificateWithConf>("j6Wk8AtmVQM");
    lib.Export<&CERT_VerifyCertificatePolicies>("wdl-XapuxKU");
    lib.Export<&CERT_VerifyCertificatePolicies2>("BQah1z-QS-w");
    lib.Export<&CERT_verifySignature>("GPRMLcwyslw");
    lib.Export<&CERT_VerifyValidityTime>("CAgB8oEGwsY");
    lib.Export<&CERT_VerifyValidityTime2>("3wferxuMV6Y");
    lib.Export<&CERT_VerifyValidityTimeWithConf>("UO2a3+5CCCs");
    lib.Export<&CRYPTO_initAsymmetricKey>("PRWr3-ytpdg");
    lib.Export<&CRYPTO_uninitAsymmetricKey>("cW7VCIMCh9A");
    lib.Export<&GC_createInstanceIDs>("u+brAYVFGUs");
    lib.Export<&getCertSigAlgo>("pOmcRglskbI");
    lib.Export<&MOCANA_freeMocana>("uBqy-2-dQ-A");
    lib.Export<&MOCANA_initMocana>("U3NHH12yORo");
    lib.Export<&RSA_verifySignature>("pBwtarKd7eg");
    lib.Export<&sceSslCheckRecvPending>("1VM0h1JrUfA");
    lib.Export<&sceSslClose>("viRXSHZYd0c");
    lib.Export<&sceSslConnect>("zXvd6iNyfgc");
    lib.Export<&sceSslCreateSslConnection>("P14ATpXc4J8");
    lib.Export<&sceSslDeleteSslConnection>("hwrHV6Pprk4");
    lib.Export<&sceSslDisableOption>("iLKz4+ukLqk");
    lib.Export<&sceSslDisableOptionInternal>("-WqxBRAUVM4");
    lib.Export<&sceSslDisableOptionInternalInsecure>("w1+L-27nYas");
    lib.Export<&sceSslEnableOption>("m-zPyAsIpco");
    lib.Export<&sceSslEnableOptionInternal>("g-zCwUKstEQ");
    lib.Export<&sceSslFreeCaCerts>("qIvLs0gYxi0");
    lib.Export<&sceSslFreeCaList>("+DzXseDVkeI");
    lib.Export<&sceSslFreeSslCertName>("RwXD8grHZHM");
    lib.Export<&sceSslGetCaCerts>("TDfQqO-gMbY");
    lib.Export<&sceSslGetCaList>("qOn+wm28wmA");
    lib.Export<&sceSslGetIssuerName>("7whYpYfHP74");

    lib.Export<&sceSslGetMemoryPoolStats>("-PoIzr3PEk0");
    lib.Export<&sceSslGetNameEntryCount>("R1ePzopYPYM");
    lib.Export<&sceSslGetNameEntryInfo>("7RBSTKGrmDA");
    lib.Export<&sceSslGetNanoSSLModuleId>("AzUipl-DpIw");
    lib.Export<&sceSslGetNotAfter>("xHpt6+2pGYk");
    lib.Export<&sceSslGetNotBefore>("Eo0S65Jy28Q");
    lib.Export<&sceSslGetSerialNumber>("DOwXL+FQMEY");
    lib.Export<&sceSslGetSslError>("0XcZknp7-Wc");
    lib.Export<&sceSslGetSubjectName>("dQReuBX9sD8");
    lib.Export<&sceSslInit>("hdpVEUDFW3s");
    lib.Export<&sceSslLoadCert>("Ab7+DH+gYyM");
    lib.Export<&sceSslLoadRootCACert>("3-643mGVFJo");
    lib.Export<&sceSslRecv>("hi0veU3L2pU");
    lib.Export<&sceSslReuseConnection>("50R2xYaYZwE");
    lib.Export<&sceSslSend>("p5bM5PPufFY");
    lib.Export<&sceSslSetMinSslVersion>("QWSxBzf6lAg");
    lib.Export<&sceSslSetSslVersion>("bKaEtQnoUuQ");
    lib.Export<&sceSslSetVerifyCallback>("E4a-ahM57QQ");
    lib.Export<&sceSslShowMemoryStat>("lnHFrZV5zAY");
    lib.Export<&sceSslTerm>("0K1yQ6Lv-Yc");
    lib.Export<&sceSslUnloadCert>("UQ+3Qu7v3cA");
    lib.Export<&SSL_acceptConnection>("26lYor6xrR4");
    lib.Export<&SSL_acceptConnectionCommon>("iHBiYOSciqY");
    lib.Export<&SSL_assignCertificateStore>("budJurAYNHc");
    lib.Export<&SSL_ASYNC_acceptConnection>("dCRcdgdoIEI");
    lib.Export<&SSL_ASYNC_closeConnection>("KI5jhdvg2S8");
    lib.Export<&SSL_ASYNC_connect>("hk+NcQTQlqI");
    lib.Export<&SSL_ASYNC_connectCommon>("rKD5kXcvN0E");
    lib.Export<&SSL_ASYNC_getRecvBuffer>("Fxq5MuWRkSw");
    lib.Export<&SSL_ASYNC_getSendBuffer>("vCpt1jyL6C4");
    lib.Export<&SSL_ASYNC_init>("wZp1hBtjV1I");
    lib.Export<&SSL_ASYNC_initServer>("P+O-4XCIODs");
    lib.Export<&SSL_ASYNC_recvMessage>("GfDzwBDRl3M");
    lib.Export<&SSL_ASYNC_recvMessage2>("oM5w6Fb4TWM");
    lib.Export<&SSL_ASYNC_sendMessage>("dim5NDlc7Vs");
    lib.Export<&SSL_ASYNC_sendMessagePending>("Qq0o-+hobOI");
    lib.Export<&SSL_ASYNC_start>("y+ZFCsZYNME");
    lib.Export<&SSL_closeConnection>("5g9cNS3IFCk");
    lib.Export<&SSL_connect>("i9AvJK-l5Jk");
    lib.Export<&SSL_connectWithCfgParam>("mgs+n71u35Y");
    lib.Export<&SSL_enableCiphers>("4hPwsDmVKZc");
    lib.Export<&SSL_findConnectionInstance>("yUd2ukhZLJI");
    lib.Export<&SSL_getCipherInfo>("J7LWSdYo0Zg");
    lib.Export<&SSL_getClientRandom>("kRb0lquIrj0");
    lib.Export<&SSL_getClientSessionInfo>("sSD8SHia8Zc");
    lib.Export<&SSL_getCookie>("eT7n5lcEYCc");
    lib.Export<&SSL_getNextSessionId>("2Irwf6Oqt4E");
    lib.Export<&SSL_getServerRandom>("s9qIeprVILk");
    lib.Export<&SSL_getSessionCache>("NRoSvM1VPm8");
    lib.Export<&SSL_getSessionFlags>("dHosoPLXaMw");
    lib.Export<&SSL_getSessionInfo>("7QgvTqUGFlU");
    lib.Export<&SSL_getSessionStatus>("ufoBDuHGOlM");
    lib.Export<&SSL_getSocketId>("EAoybreRrGU");
    lib.Export<&SSL_getSSLTLSVersion>("ElUzZAXIvY0");
    lib.Export<&SSL_init>("Wi9eDU54UCU");
    lib.Export<&SSL_initiateRehandshake>("BSqmh5B4KTg");
    lib.Export<&SSL_initServerCert>("xIFe7m4wqX4");
    lib.Export<&SSL_ioctl>("zlMZOG3VDYg");
    lib.Export<&SSL_isSessionSSL>("fje5RYUa+2g");
    lib.Export<&SSL_lockSessionCacheMutex>("IKENWUUd8bk");
    lib.Export<&SSL_lookupAlert>("n6-12LafAeA");
    lib.Export<&SSL_negotiateConnection>("H4Z3ShBNjSA");
    lib.Export<&SSL_recv>("9PTAJclcW50");
    lib.Export<&SSL_recvPending>("NrZz0ZgQrao");

    lib.Export<&SSL_releaseTables>("SHInb+l58Bs");
    lib.Export<&SSL_retrieveServerNameList>("f0MBRCQeOEg");
    lib.Export<&SSL_rngFun>("6J0PLGaYl0Y");
    lib.Export<&SSL_send>("MoaZ6-hDS-k");
    lib.Export<&SSL_sendAlert>("H02lfd0hCG0");
    lib.Export<&SSL_sendPending>("nXlhepw9ztI");
    lib.Export<&SSL_setCookie>("Bf0pzkQc6CU");
    lib.Export<&SSL_setServerCert>("dSP1n53RtVw");
    lib.Export<&SSL_setServerNameList>("kNIvrkD-XJk");
    lib.Export<&SSL_setSessionFlags>("pbTq-nEsN1w");
    lib.Export<&SSL_shutdown>("-UDxVMs9h9M");
    lib.Export<&SSL_sslSettings>("nH9FVvfZhCs");
    lib.Export<&SSL_validateCertParam>("2Bd7UoCRhQ8");
    lib.Export<&VLONG_freeVlongQueue>("wcVuyTUr5ys");
    lib.Export<&Func_22E76E60BC0587D7>("IuduYLwFh9c");
    lib.Export<&Func_28F8791A771D39C7>("KPh5GncdOcc");
}

} // namespace Libraries::Ssl
