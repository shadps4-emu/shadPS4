// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "common/elf_info.h"
#include "common/logging/log.h"
#include "core/libraries/error_codes.h"
#include "core/libraries/libs.h"
#include "core/libraries/np/np_error.h"
#include "core/libraries/np/np_manager.h"
#include "core/libraries/np/np_web_api/np_web_api.h"
#include "core/libraries/np/np_web_api/np_web_api_internal.h"

#include <array>
#include <mutex>
#include <fmt/format.h>
#include <magic_enum/magic_enum.hpp>

namespace Libraries::Np::NpWebApi {

static bool g_is_initialized = false;
static s32 g_active_library_contexts = 0;

static std::string DecodeBase64(std::string_view in) {
    auto val = [](char c) -> int {
        if (c >= 'A' && c <= 'Z')
            return c - 'A';
        if (c >= 'a' && c <= 'z')
            return c - 'a' + 26;
        if (c >= '0' && c <= '9')
            return c - '0' + 52;
        if (c == '+')
            return 62;
        if (c == '/')
            return 63;
        return -1;
    };
    std::string out;
    int buf = 0, bits = 0;
    for (char c : in) {
        if (c == '=' || c == '\0')
            break;
        const int v = val(c);
        if (v < 0)
            continue; // skip whitespace / invalid chars
        buf = (buf << 6) | v;
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            out.push_back(static_cast<char>((buf >> bits) & 0xFF));
        }
    }
    return out;
}

s32 PS4_SYSV_ABI sceNpWebApiCreateContext(s32 libCtxId, OrbisNpOnlineId* onlineId) {
    if (libCtxId >= 0x8000) {
        return ORBIS_NP_WEBAPI_ERROR_INVALID_LIB_CONTEXT_ID;
    }
    if (onlineId == nullptr) {
        return ORBIS_NP_WEBAPI_ERROR_INVALID_ARGUMENT;
    }
    return createUserContextWithOnlineId(libCtxId, onlineId);
}

s32 PS4_SYSV_ABI sceNpWebApiCreatePushEventFilter(
    s32 libCtxId, const OrbisNpWebApiPushEventFilterParameter* pFilterParam, u64 filterParamNum) {
    if (pFilterParam == nullptr || filterParamNum == 0) {
        return ORBIS_NP_WEBAPI_ERROR_INVALID_ARGUMENT;
    }
    LOG_WARNING(Lib_NpWebApi, "called, libCtxId = {:#x}", libCtxId);
    return createPushEventFilter(libCtxId, pFilterParam, filterParamNum);
}

s32 PS4_SYSV_ABI sceNpWebApiCreateServicePushEventFilter(
    s32 libCtxId, s32 handleId, const char* pNpServiceName, OrbisNpServiceLabel npServiceLabel,
    const OrbisNpWebApiServicePushEventFilterParameter* pFilterParam, u64 filterParamNum) {
    if (pNpServiceName == nullptr || pFilterParam == nullptr || filterParamNum == 0) {
        return ORBIS_NP_WEBAPI_ERROR_INVALID_ARGUMENT;
    }
    if (getCompiledSdkVersion() >= Common::ElfInfo::FW_200 &&
        npServiceLabel == ORBIS_NP_INVALID_SERVICE_LABEL) {
        return ORBIS_NP_WEBAPI_ERROR_INVALID_ARGUMENT;
    }
    LOG_WARNING(Lib_NpWebApi,
                "called, libCtxId = {:#x}, handleId = {:#x}, pNpServiceName = '{}', "
                "npServiceLabel = {:#x}",
                libCtxId, handleId, pNpServiceName, npServiceLabel);
    return createServicePushEventFilter(libCtxId, handleId, pNpServiceName, npServiceLabel,
                                        pFilterParam, filterParamNum);
}

s32 PS4_SYSV_ABI sceNpWebApiDeletePushEventFilter(s32 libCtxId, s32 filterId) {
    LOG_INFO(Lib_NpWebApi, "called, libCtxId = {:#x}, filterId = {:#x}", libCtxId, filterId);
    return deletePushEventFilter(libCtxId, filterId);
}

s32 PS4_SYSV_ABI sceNpWebApiDeleteServicePushEventFilter(s32 libCtxId, s32 filterId) {
    LOG_INFO(Lib_NpWebApi, "called, libCtxId = {:#x}, filterId = {:#x}", libCtxId, filterId);
    return deleteServicePushEventFilter(libCtxId, filterId);
}

s32 PS4_SYSV_ABI sceNpWebApiRegisterExtdPushEventCallback(s32 titleUserCtxId, s32 filterId,
                                                          OrbisNpWebApiExtdPushEventCallback cbFunc,
                                                          void* pUserArg) {
    if (cbFunc == nullptr) {
        return ORBIS_NP_WEBAPI_ERROR_INVALID_ARGUMENT;
    }
    LOG_INFO(Lib_NpWebApi, "called, titleUserCtxId = {:#x}, filterId = {:#x}, cbFunc = {}",
             titleUserCtxId, filterId, fmt::ptr(cbFunc));
    return registerExtdPushEventCallback(titleUserCtxId, filterId, cbFunc, nullptr, pUserArg);
}

s32 PS4_SYSV_ABI sceNpWebApiRegisterNotificationCallback(s32 titleUserCtxId,
                                                         OrbisNpWebApiNotificationCallback cbFunc,
                                                         void* pUserArg) {
    if (cbFunc == nullptr) {
        return ORBIS_NP_WEBAPI_ERROR_INVALID_ARGUMENT;
    }
    LOG_INFO(Lib_NpWebApi, "called, titleUserCtxId = {:#x}, cbFunc = {}", titleUserCtxId,
             fmt::ptr(cbFunc));
    return registerNotificationCallback(titleUserCtxId, cbFunc, pUserArg);
}

s32 PS4_SYSV_ABI sceNpWebApiRegisterPushEventCallback(s32 titleUserCtxId, s32 filterId,
                                                      OrbisNpWebApiPushEventCallback cbFunc,
                                                      void* pUserArg) {
    if (getCompiledSdkVersion() >= Common::ElfInfo::FW_100 && cbFunc == nullptr) {
        return ORBIS_NP_WEBAPI_ERROR_INVALID_ARGUMENT;
    }
    LOG_INFO(Lib_NpWebApi, "called, titleUserCtxId = {:#x}, filterId = {:#x}, cbFunc = {}",
             titleUserCtxId, filterId, fmt::ptr(cbFunc));
    return registerPushEventCallback(titleUserCtxId, filterId, cbFunc, pUserArg);
}

s32 PS4_SYSV_ABI sceNpWebApiRegisterServicePushEventCallback(
    s32 titleUserCtxId, s32 filterId, OrbisNpWebApiServicePushEventCallback cbFunc,
    void* pUserArg) {
    if (getCompiledSdkVersion() >= Common::ElfInfo::FW_100 && cbFunc == nullptr) {
        return ORBIS_NP_WEBAPI_ERROR_INVALID_ARGUMENT;
    }
    LOG_INFO(Lib_NpWebApi, "called, titleUserCtxId = {:#x}, filterId = {:#x}, cbFunc = {}",
             titleUserCtxId, filterId, fmt::ptr(cbFunc));
    return registerServicePushEventCallback(titleUserCtxId, filterId, cbFunc, nullptr, nullptr,
                                            pUserArg);
}

s32 PS4_SYSV_ABI sceNpWebApiUnregisterNotificationCallback(s32 titleUserCtxId) {
    LOG_INFO(Lib_NpWebApi, "called, titleUserCtxId = {:#x}", titleUserCtxId);
    return unregisterNotificationCallback(titleUserCtxId);
}

s32 PS4_SYSV_ABI sceNpWebApiUnregisterPushEventCallback(s32 titleUserCtxId, s32 callbackId) {
    LOG_INFO(Lib_NpWebApi, "called, titleUserCtxId = {:#x}, callbackId = {:#x}", titleUserCtxId,
             callbackId);
    return unregisterPushEventCallback(titleUserCtxId, callbackId);
}

s32 PS4_SYSV_ABI sceNpWebApiUnregisterServicePushEventCallback(s32 titleUserCtxId, s32 callbackId) {
    LOG_INFO(Lib_NpWebApi, "called, titleUserCtxId = {:#x}, callbackId = {:#x}", titleUserCtxId,
             callbackId);
    return unregisterServicePushEventCallback(titleUserCtxId, callbackId);
}

s32 PS4_SYSV_ABI sceNpWebApiAbortHandle(s32 libCtxId, s32 handleId) {
    LOG_INFO(Lib_NpWebApi, "called, libCtxId = {:#x}, handleId = {:#x}", libCtxId, handleId);
    return abortHandle(libCtxId, handleId);
}

s32 PS4_SYSV_ABI sceNpWebApiAbortRequest(s64 requestId) {
    LOG_INFO(Lib_NpWebApi, "called, requestId = {:#x}", requestId);
    return abortRequest(requestId);
}

s32 PS4_SYSV_ABI sceNpWebApiAddHttpRequestHeader(s64 requestId, const char* pFieldName,
                                                 const char* pValue) {
    LOG_INFO(Lib_NpWebApi, "called, requestId = {:#x}, pFieldName = '{}', pValue = '{}'", requestId,
             (pFieldName ? pFieldName : "null"), (pValue ? pValue : "null"));
    if (pFieldName == nullptr || pValue == nullptr)
        return ORBIS_NP_WEBAPI_ERROR_INVALID_ARGUMENT;
    return addHttpRequestHeaderInternal(requestId, pFieldName, pValue);
}

s32 PS4_SYSV_ABI sceNpWebApiAddMultipartPart(s64 requestId,
                                             const OrbisNpWebApiMultipartPartParameter* pParam,
                                             s32* pIndex) {
    LOG_INFO(Lib_NpWebApi, "called, requestId = {:#x}, headerNum = {}, contentLength = {}",
             requestId, (pParam ? pParam->headerNum : 0), (pParam ? pParam->contentLength : 0));
    return addMultipartPart(requestId, pParam, pIndex);
}

void PS4_SYSV_ABI sceNpWebApiCheckTimeout() {
    LOG_TRACE(Lib_NpWebApi, "called");
    if (!g_is_initialized) {
        return;
    }
    return checkTimeout();
}

s32 PS4_SYSV_ABI sceNpWebApiClearAllUnusedConnection(s32 userCtxId,
                                                     bool bRemainKeepAliveConnection) {
    LOG_ERROR(Lib_NpWebApi,
              "called (STUBBED), userCtxId = {:#x}, "
              "bRemainKeepAliveConnection = {}",
              userCtxId, bRemainKeepAliveConnection);
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNpWebApiClearUnusedConnection(s32 userCtxId, const char* pApiGroup,
                                                  bool bRemainKeepAliveConnection) {
    LOG_ERROR(Lib_NpWebApi,
              "called (STUBBED), userCtxId = {:#x}, "
              "pApiGroup = '{}', bRemainKeepAliveConnection = {}",
              userCtxId, (pApiGroup ? pApiGroup : "null"), bRemainKeepAliveConnection);
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNpWebApiCreateContextA(s32 libCtxId,
                                           Libraries::UserService::OrbisUserServiceUserId userId) {
    if (libCtxId >= 0x8000) {
        return ORBIS_NP_WEBAPI_ERROR_INVALID_LIB_CONTEXT_ID;
    }
    if (userId == Libraries::UserService::ORBIS_USER_SERVICE_USER_ID_INVALID) {
        return ORBIS_NP_WEBAPI_ERROR_INVALID_ARGUMENT;
    }
    return createUserContext(libCtxId, userId);
}

s32 PS4_SYSV_ABI sceNpWebApiCreateExtdPushEventFilter(
    s32 libCtxId, s32 handleId, const char* pNpServiceName, OrbisNpServiceLabel npServiceLabel,
    const OrbisNpWebApiExtdPushEventFilterParameter* pFilterParam, u64 filterParamNum) {
    if ((pNpServiceName != nullptr && npServiceLabel == ORBIS_NP_INVALID_SERVICE_LABEL) ||
        pFilterParam == nullptr || filterParamNum == 0) {
        return ORBIS_NP_WEBAPI_ERROR_INVALID_ARGUMENT;
    }

    LOG_INFO(
        Lib_NpWebApi,
        "called, libCtxId = {:#x}, handleId = {:#x}, pNpServiceName = '{}', npServiceLabel = {:#x}",
        libCtxId, handleId, (pNpServiceName ? pNpServiceName : "null"), npServiceLabel);
    return createExtendedPushEventFilter(libCtxId, handleId, pNpServiceName, npServiceLabel,
                                         pFilterParam, filterParamNum, false);
}

s32 PS4_SYSV_ABI sceNpWebApiCreateHandle(s32 libCtxId) {
    return createHandle(libCtxId);
}

s32 PS4_SYSV_ABI sceNpWebApiCreateMultipartRequest(s32 titleUserCtxId, const char* pApiGroup,
                                                   const char* pPath,
                                                   OrbisNpWebApiHttpMethod method,
                                                   s64* pRequestId) {
    if (pApiGroup == nullptr || pPath == nullptr) {
        return ORBIS_NP_WEBAPI_ERROR_INVALID_ARGUMENT;
    }

    if (getCompiledSdkVersion() >= Common::ElfInfo::FW_250 &&
        method > OrbisNpWebApiHttpMethod::ORBIS_NP_WEBAPI_HTTP_METHOD_DELETE) {
        return ORBIS_NP_WEBAPI_ERROR_INVALID_ARGUMENT;
    }

    LOG_INFO(Lib_NpWebApi,
             "called, titleUserCtxId = {:#x}, pApiGroup = '{}', pPath = '{}', method = {}",
             titleUserCtxId, pApiGroup, pPath, magic_enum::enum_name(method));

    return createRequest(titleUserCtxId, pApiGroup, pPath, method, nullptr, nullptr, pRequestId,
                         true);
}

s32 PS4_SYSV_ABI sceNpWebApiCreateRequest(s32 titleUserCtxId, const char* pApiGroup,
                                          const char* pPath, OrbisNpWebApiHttpMethod method,
                                          const OrbisNpWebApiContentParameter* pContentParameter,
                                          s64* pRequestId) {
    if (pApiGroup == nullptr || pPath == nullptr) {
        return ORBIS_NP_WEBAPI_ERROR_INVALID_ARGUMENT;
    }

    if (pContentParameter != nullptr && pContentParameter->contentLength != 0 &&
        pContentParameter->pContentType == nullptr) {
        return ORBIS_NP_WEBAPI_ERROR_INVALID_CONTENT_PARAMETER;
    }

    if (getCompiledSdkVersion() >= Common::ElfInfo::FW_250 &&
        method > OrbisNpWebApiHttpMethod::ORBIS_NP_WEBAPI_HTTP_METHOD_DELETE) {
        return ORBIS_NP_WEBAPI_ERROR_INVALID_ARGUMENT;
    }

    LOG_INFO(Lib_NpWebApi,
             "called, titleUserCtxId = {:#x}, pApiGroup = '{}', pPath = '{}', method = {}",
             titleUserCtxId, pApiGroup, pPath, magic_enum::enum_name(method));

    return createRequest(titleUserCtxId, pApiGroup, pPath, method, pContentParameter, nullptr,
                         pRequestId, false);
}

s32 PS4_SYSV_ABI sceNpWebApiDeleteContext(s32 titleUserCtxId) {
    LOG_INFO(Lib_NpWebApi, "called titleUserCtxId = {:#x}", titleUserCtxId);
    return deleteUserContext(titleUserCtxId);
}

s32 PS4_SYSV_ABI sceNpWebApiDeleteExtdPushEventFilter(s32 libCtxId, s32 filterId) {
    LOG_INFO(Lib_NpWebApi, "called libCtxId = {:#x}, filterId = {:#x}", libCtxId, filterId);
    return deleteExtendedPushEventFilter(libCtxId, filterId);
}

s32 PS4_SYSV_ABI sceNpWebApiDeleteHandle(s32 libCtxId, s32 handleId) {
    LOG_INFO(Lib_NpWebApi, "called libCtxId = {:#x}, handleId = {:#x}", libCtxId, handleId);
    return deleteHandle(libCtxId, handleId);
}

s32 PS4_SYSV_ABI sceNpWebApiDeleteRequest(s64 requestId) {
    LOG_INFO(Lib_NpWebApi, "called requestId = {:#x}", requestId);
    return deleteRequest(requestId);
}

s32 PS4_SYSV_ABI sceNpWebApiGetConnectionStats(s32 userCtxId, const char* pApiGroup,
                                               OrbisNpWebApiConnectionStats* pStats) {
    LOG_ERROR(Lib_NpWebApi,
              "called (STUBBED), userCtxId = {:#x}, "
              "pApiGroup = '{}', pStats = {}",
              userCtxId, (pApiGroup ? pApiGroup : "null"), fmt::ptr(pStats));
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNpWebApiGetErrorCode() {
    const s32 code = getLastWebApiError();
    LOG_INFO(Lib_NpWebApi, "called, lastErrorCode = {:#x}", code);
    return code;
}

s32 PS4_SYSV_ABI sceNpWebApiGetHttpResponseHeaderValue(s64 requestId, const char* pFieldName,
                                                       char* pValue, u64 valueSize) {
    LOG_INFO(Lib_NpWebApi, "called, requestId = {:#x}, pFieldName = '{}', valueSize = {}",
             requestId, (pFieldName ? pFieldName : "null"), valueSize);
    if (pFieldName == nullptr || pValue == nullptr || valueSize == 0)
        return ORBIS_NP_WEBAPI_ERROR_INVALID_ARGUMENT;
    return getHttpResponseHeaderValueInternal(requestId, pFieldName, pValue, valueSize, nullptr);
}

s32 PS4_SYSV_ABI sceNpWebApiGetHttpResponseHeaderValueLength(s64 requestId, const char* pFieldName,
                                                             u64* pValueLength) {
    LOG_INFO(Lib_NpWebApi, "called, requestId = {:#x}, pFieldName = '{}'", requestId,
             (pFieldName ? pFieldName : "null"));
    if (pFieldName == nullptr || pValueLength == nullptr)
        return ORBIS_NP_WEBAPI_ERROR_INVALID_ARGUMENT;
    return getHttpResponseHeaderValueInternal(requestId, pFieldName, nullptr, 0, pValueLength);
}

s32 PS4_SYSV_ABI sceNpWebApiGetHttpStatusCode(s64 requestId, s32* out_status_code) {
    LOG_INFO(Lib_NpWebApi, "called, requestId = {:#x}", requestId);
    // On newer SDKs, NULL output pointer is invalid
    if (getCompiledSdkVersion() > Common::ElfInfo::FW_100 && out_status_code == nullptr)
        return ORBIS_NP_WEBAPI_ERROR_INVALID_ARGUMENT;
    s32 returncode = getHttpStatusCodeInternal(requestId, out_status_code);
    return returncode;
}

s32 PS4_SYSV_ABI sceNpWebApiGetMemoryPoolStats(s32 libCtxId,
                                               OrbisNpWebApiMemoryPoolStats* pCurrentStat) {
    LOG_ERROR(Lib_NpWebApi, "called (STUBBED), libCtxId = {:#x}, pCurrentStat = {}", libCtxId,
              fmt::ptr(pCurrentStat));
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNpWebApiInitialize(s32 libHttpCtxId, u64 poolSize) {
    LOG_INFO(Lib_NpWebApi, "called, libHttpCtxId = {:#x}, poolSize = {:#x} bytes", libHttpCtxId,
             poolSize);
    if (!g_is_initialized) {
        g_is_initialized = true;
        s32 result = initializeLibrary();
        if (result < ORBIS_OK) {
            return result;
        }
    }

    s32 result = createLibraryContext(libHttpCtxId, poolSize, nullptr, 0);
    if (result >= ORBIS_OK) {
        g_active_library_contexts++;
    }
    return result;
}

s32 PS4_SYSV_ABI sceNpWebApiInitializeForPresence(s32 libHttpCtxId, u64 poolSize) {
    LOG_INFO(Lib_NpWebApi, "called, libHttpCtxId = {:#x}, poolSize = {:#x} bytes", libHttpCtxId,
             poolSize);
    if (!g_is_initialized) {
        g_is_initialized = true;
        s32 result = initializeLibrary();
        if (result < ORBIS_OK) {
            return result;
        }
    }

    s32 result = createLibraryContext(libHttpCtxId, poolSize, nullptr, 3);
    if (result >= ORBIS_OK) {
        g_active_library_contexts++;
    }
    return result;
}

s32 PS4_SYSV_ABI sceNpWebApiIntCreateCtxIndExtdPushEventFilter(
    s32 libCtxId, s32 handleId, const OrbisNpWebApiExtdPushEventFilterParameter* pFilterParam,
    u64 filterParamNum) {
    if (pFilterParam == nullptr || filterParamNum == 0) {
        return ORBIS_NP_WEBAPI_ERROR_INVALID_ARGUMENT;
    }

    LOG_INFO(Lib_NpWebApi, "called, libCtxId = {:#x}, handleId = {:#x}", libCtxId, handleId);
    return createExtendedPushEventFilter(libCtxId, handleId, nullptr,
                                         ORBIS_NP_INVALID_SERVICE_LABEL, pFilterParam,
                                         filterParamNum, true);
}

s32 PS4_SYSV_ABI sceNpWebApiIntCreateRequest(
    s32 titleUserCtxId, const char* pApiGroup, const char* pPath, OrbisNpWebApiHttpMethod method,
    const OrbisNpWebApiContentParameter* pContentParameter,
    const OrbisNpWebApiIntCreateRequestExtraArgs* pInternalArgs, s64* pRequestId) {
    LOG_INFO(Lib_NpWebApi, "called");
    if (pApiGroup == nullptr || pPath == nullptr ||
        method > OrbisNpWebApiHttpMethod::ORBIS_NP_WEBAPI_HTTP_METHOD_PATCH) {
        return ORBIS_NP_WEBAPI_ERROR_INVALID_ARGUMENT;
    }

    if (pContentParameter != nullptr && pContentParameter->contentLength != 0 &&
        pContentParameter->pContentType == nullptr) {
        return ORBIS_NP_WEBAPI_ERROR_INVALID_CONTENT_PARAMETER;
    }

    LOG_INFO(Lib_NpWebApi,
             "called, titleUserCtxId = {:#x}, pApiGroup = '{}', pPath = '{}', method = {}",
             titleUserCtxId, pApiGroup, pPath, magic_enum::enum_name(method));

    return createRequest(titleUserCtxId, pApiGroup, pPath, method, pContentParameter, pInternalArgs,
                         pRequestId, false);
}

s32 PS4_SYSV_ABI sceNpWebApiIntCreateServicePushEventFilter(
    s32 libCtxId, s32 handleId, const char* pNpServiceName, OrbisNpServiceLabel npServiceLabel,
    const OrbisNpWebApiServicePushEventFilterParameter* pFilterParam, u64 filterParamNum) {
    if (pFilterParam == nullptr || filterParamNum == 0) {
        return ORBIS_NP_WEBAPI_ERROR_INVALID_ARGUMENT;
    }
    LOG_WARNING(Lib_NpWebApi,
                "called, libCtxId = {:#x}, handleId = {:#x}, pNpServiceName = '{}', "
                "npServiceLabel = {:#x}",
                libCtxId, handleId, (pNpServiceName ? pNpServiceName : "null"), npServiceLabel);
    return createServicePushEventFilter(libCtxId, handleId, pNpServiceName, npServiceLabel,
                                        pFilterParam, filterParamNum);
}

s32 PS4_SYSV_ABI sceNpWebApiIntInitialize(const OrbisNpWebApiIntInitializeArgs* args) {
    LOG_INFO(Lib_NpWebApi, "called");
    if (args == nullptr || args->structSize != sizeof(OrbisNpWebApiIntInitializeArgs)) {
        return ORBIS_NP_WEBAPI_ERROR_INVALID_ARGUMENT;
    }

    if (!g_is_initialized) {
        g_is_initialized = true;
        s32 result = initializeLibrary();
        if (result < ORBIS_OK) {
            return result;
        }
    }

    s32 result = createLibraryContext(args->libHttpCtxId, args->poolSize, args->name, 2);
    if (result >= ORBIS_OK) {
        g_active_library_contexts++;
    }
    return result;
}

s32 PS4_SYSV_ABI sceNpWebApiIntRegisterServicePushEventCallback(
    s32 titleUserCtxId, s32 filterId, OrbisNpWebApiInternalServicePushEventCallback cbFunc,
    void* pUserArg) {
    if (cbFunc == nullptr) {
        return ORBIS_NP_WEBAPI_ERROR_INVALID_ARGUMENT;
    }
    LOG_INFO(Lib_NpWebApi, "called, titleUserCtxId = {:#x}, cbFunc = {}", titleUserCtxId,
             fmt::ptr(cbFunc));
    return registerServicePushEventCallback(titleUserCtxId, filterId, nullptr, cbFunc, nullptr,
                                            pUserArg);
}

s32 PS4_SYSV_ABI sceNpWebApiIntRegisterServicePushEventCallbackA(
    s32 titleUserCtxId, s32 filterId, OrbisNpWebApiInternalServicePushEventCallbackA cbFunc,
    void* pUserArg) {
    if (cbFunc == nullptr) {
        return ORBIS_NP_WEBAPI_ERROR_INVALID_ARGUMENT;
    }
    LOG_INFO(Lib_NpWebApi, "called, titleUserCtxId = {:#x}, cbFunc = {}", titleUserCtxId,
             fmt::ptr(cbFunc));
    return registerServicePushEventCallback(titleUserCtxId, filterId, nullptr, nullptr, cbFunc,
                                            pUserArg);
}

s32 PS4_SYSV_ABI sceNpWebApiReadData(s64 requestId, void* pData, u64 size) {
    LOG_INFO(Lib_NpWebApi, "called, requestId = {:#x}, pData = {}, size = {:#x}", requestId,
             fmt::ptr(pData), size);
    if (pData == nullptr || size == 0)
        return ORBIS_NP_WEBAPI_ERROR_INVALID_ARGUMENT;

    return readDataInternal(requestId, pData, size);
}

s32 PS4_SYSV_ABI sceNpWebApiRegisterExtdPushEventCallbackA(
    s32 titleUserCtxId, s32 filterId, OrbisNpWebApiExtdPushEventCallbackA cbFunc, void* pUserArg) {
    if (cbFunc == nullptr) {
        return ORBIS_NP_WEBAPI_ERROR_INVALID_ARGUMENT;
    }
    LOG_INFO(Lib_NpWebApi, "called, titleUserCtxId = {:#x}, cbFunc = {}", titleUserCtxId,
             fmt::ptr(cbFunc));
    return registerExtdPushEventCallbackA(titleUserCtxId, filterId, cbFunc, pUserArg);
}

s32 PS4_SYSV_ABI sceNpWebApiSendMultipartRequest(s64 requestId, s32 partIndex, const void* pData,
                                                 u64 dataSize) {
    if (partIndex <= 0 || pData == nullptr || dataSize == 0) {
        return ORBIS_NP_WEBAPI_ERROR_INVALID_ARGUMENT;
    }

    LOG_INFO(Lib_NpWebApi,
             "called, requestId = {:#x}, "
             "partIndex = {:#x}, pData = {}, dataSize = {:#x}",
             requestId, partIndex, fmt::ptr(pData), dataSize);
    return sendRequest(requestId, partIndex, pData, dataSize, 0, nullptr);
}

s32 PS4_SYSV_ABI
sceNpWebApiSendMultipartRequest2(s64 requestId, s32 partIndex, const void* pData, u64 dataSize,
                                 OrbisNpWebApiResponseInformationOption* pRespInfoOption) {
    if (partIndex <= 0 || pData == nullptr || dataSize == 0) {
        return ORBIS_NP_WEBAPI_ERROR_INVALID_ARGUMENT;
    }

    LOG_INFO(Lib_NpWebApi,
             "called, requestId = {:#x}, "
             "partIndex = {:#x}, pData = {}, dataSize = {:#x}, pRespInfoOption = {}",
             requestId, partIndex, fmt::ptr(pData), dataSize, fmt::ptr(pRespInfoOption));
    return sendRequest(requestId, partIndex, pData, dataSize, 1, pRespInfoOption);
}

s32 PS4_SYSV_ABI sceNpWebApiSendRequest(s64 requestId, const void* pData, u64 dataSize) {
    LOG_INFO(Lib_NpWebApi, "called, requestId = {:#x}, pData = {}, dataSize = {:#x}", requestId,
             fmt::ptr(pData), dataSize);
    return sendRequest(requestId, 0, pData, dataSize, 0, nullptr);
}

s32 PS4_SYSV_ABI sceNpWebApiSendRequest2(s64 requestId, const void* pData, u64 dataSize,
                                         OrbisNpWebApiResponseInformationOption* pRespInfoOption) {
    LOG_INFO(Lib_NpWebApi,
             "called, requestId = {:#x}, "
             "pData = {}, dataSize = {:#x}, pRespInfoOption = {}",
             requestId, fmt::ptr(pData), dataSize, fmt::ptr(pRespInfoOption));
    return sendRequest(requestId, 0, pData, dataSize, 1, pRespInfoOption);
}

s32 PS4_SYSV_ABI sceNpWebApiSetHandleTimeout(s32 libCtxId, s32 handleId, u32 timeout) {
    LOG_INFO(Lib_NpWebApi, "called, libCtxId = {:#x}, handleId = {:#x}, timeout = {} ms", libCtxId,
             handleId, timeout);
    return setHandleTimeout(libCtxId, handleId, timeout);
}

s32 PS4_SYSV_ABI sceNpWebApiSetMaxConnection(s32 libCtxId, s32 maxConnection) {
    LOG_ERROR(Lib_NpWebApi, "called (STUBBED), libCtxId = {:#x}, maxConnection = {}", libCtxId,
              maxConnection);
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNpWebApiSetMultipartContentType(s64 requestId, const char* pTypeName,
                                                    const char* pBoundary) {
    LOG_INFO(Lib_NpWebApi, "called, requestId = {:#x}, pTypeName = '{}', pBoundary = '{}'",
             requestId, (pTypeName ? pTypeName : "null"), (pBoundary ? pBoundary : "null"));
    return setMultipartContentType(requestId, pTypeName, pBoundary);
}

s32 PS4_SYSV_ABI sceNpWebApiSetRequestTimeout(s64 requestId, u32 timeout) {
    LOG_INFO(Lib_NpWebApi, "called, requestId = {:#x}, timeout = {} ms", requestId, timeout);
    return setRequestTimeout(requestId, timeout);
}

s32 PS4_SYSV_ABI sceNpWebApiTerminate(s32 libCtxId) {
    LOG_INFO(Lib_NpWebApi, "called, libCtxId = {:#x}", libCtxId);
    s32 result = terminateContext(libCtxId);
    if (result != ORBIS_OK) {
        return result;
    }

    g_active_library_contexts--;
    if (g_active_library_contexts == 0) {
        g_is_initialized = false;
    }
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNpWebApiUnregisterExtdPushEventCallback(s32 titleUserCtxId, s32 callbackId) {
    LOG_INFO(Lib_NpWebApi, "called, titleUserCtxId = {:#x}, callbackId = {:#x}", titleUserCtxId,
             callbackId);
    return unregisterExtdPushEventCallback(titleUserCtxId, callbackId);
}

s32 PS4_SYSV_ABI sceNpWebApiUtilityParseNpId(const char* pJsonNpId,
                                             Libraries::Np::OrbisNpId* pNpId) {
    if (pJsonNpId == nullptr) {
        return ORBIS_NP_ERROR_INVALID_ARGUMENT;
    }
    // Decode and parse the serialized npId. Format: "<handle>@<seg>[/<seg>][.<seg>]".
    // The part before '@' is the online-id handle (<=16 bytes); the segments after,
    // with their '/' and '.' separators removed, concatenate into the 8-byte opt
    const std::string decoded = DecodeBase64(pJsonNpId);
    std::string handle;
    std::string opt;
    const size_t at = decoded.find('@');
    if (at == std::string::npos) {
        handle = decoded;
    } else {
        handle = decoded.substr(0, at);
        for (size_t i = at + 1; i < decoded.size(); ++i) {
            const char c = decoded[i];
            if (c != '/' && c != '.') {
                opt.push_back(c);
            }
        }
    }
    if (pNpId != nullptr) {
        std::memset(pNpId, 0, sizeof(Libraries::Np::OrbisNpId));
        std::memcpy(pNpId->handle.data, handle.data(),
                    std::min<size_t>(handle.size(), ORBIS_NP_ONLINEID_MAX_LENGTH));
        std::memcpy(pNpId->opt, opt.data(), std::min<size_t>(opt.size(), sizeof(pNpId->opt)));
        pNpId->reserved[0] = 0x01; // valid-handle flag, as the PRX sets
    }
    LOG_INFO(Lib_NpWebApi, "parsed npId -> handle='{}' opt='{}'", handle, opt);
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNpWebApiVshInitialize(s32 libHttpCtxId, u64 poolSize) {
    LOG_INFO(Lib_NpWebApi, "called, libHttpCtxId = {:#x}, poolSize = {:#x} bytes", libHttpCtxId,
             poolSize);
    if (!g_is_initialized) {
        g_is_initialized = true;
        s32 result = initializeLibrary();
        if (result < ORBIS_OK) {
            return result;
        }
    }

    s32 result = createLibraryContext(libHttpCtxId, poolSize, nullptr, 4);
    if (result >= ORBIS_OK) {
        g_active_library_contexts++;
    }
    return result;
}

s32 PS4_SYSV_ABI Func_064C4ED1EDBEB9E8() {
    LOG_ERROR(Lib_NpWebApi, "(STUBBED) called");
    return ORBIS_OK;
}

struct WebApiCppUserCtx {
    const void* const* vtable;
    s32 lib_ctx_id;
    s32 user_ctx_id;
};

struct WebApiCppFeedClient {
    const void* const* vtable;
    void* allocator;
    void* user_ctx;
};

static void PS4_SYSV_ABI WebApiCppUserCtxDtor(WebApiCppUserCtx* self) {
    if (self != nullptr && self->user_ctx_id != -1) {
        sceNpWebApiDeleteContext(self->user_ctx_id);
        self->user_ctx_id = -1;
    }
}

static void PS4_SYSV_ABI WebApiCppNoopDtor(void*) {}

static const std::array<const void*, 2> g_webapi_user_ctx_vtable = {
    reinterpret_cast<const void*>(&WebApiCppUserCtxDtor),
    reinterpret_cast<const void*>(&WebApiCppUserCtxDtor),
};

static const std::array<const void*, 2> g_webapi_feed_client_vtable = {
    reinterpret_cast<const void*>(&WebApiCppNoopDtor),
    reinterpret_cast<const void*>(&WebApiCppNoopDtor),
};

s32 PS4_SYSV_ABI Func_0783955D4E9563DA(WebApiCppFeedClient* self, void* allocator, void* user_ctx) {
    if (self != nullptr) {
        self->vtable = g_webapi_feed_client_vtable.data();
        self->allocator = allocator;
        self->user_ctx = user_ctx;
    }
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI Func_1A6D77F3FD8323A8() {
    LOG_ERROR(Lib_NpWebApi, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI Func_1E0693A26FE0F954() {
    LOG_ERROR(Lib_NpWebApi, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI Func_24A9B5F1D77000CF() {
    LOG_DEBUG(Lib_NpWebApi, "called (offline)");
    return ORBIS_NP_WEBAPI_ERROR_NOT_SIGNED_IN;
}

s32 PS4_SYSV_ABI Func_24AAA6F50E4C2361() {
    LOG_ERROR(Lib_NpWebApi, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI Func_24D8853D6B47FC79() {
    LOG_ERROR(Lib_NpWebApi, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI Func_279B3E9C7C4A9DC5() {
    LOG_ERROR(Lib_NpWebApi, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI Func_28461E29E9F8D697() {
    LOG_ERROR(Lib_NpWebApi, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI Func_3C29624704FAB9E0() {
    LOG_ERROR(Lib_NpWebApi, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI Func_3F027804ED2EC11E(WebApiCppUserCtx* self) {
    if (self != nullptr) {
        self->vtable = g_webapi_user_ctx_vtable.data();
        self->lib_ctx_id = -1;
        self->user_ctx_id = -1;
    }
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI Func_4066C94E782997CD() {
    LOG_ERROR(Lib_NpWebApi, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI Func_47C85356815DBE90() {
    LOG_ERROR(Lib_NpWebApi, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI Func_4FCE8065437E3B87() {
    LOG_ERROR(Lib_NpWebApi, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI Func_536280BE3DABB521() {
    LOG_ERROR(Lib_NpWebApi, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI Func_57A0E1BC724219F3() {
    LOG_ERROR(Lib_NpWebApi, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI Func_5819749C040B6637() {
    LOG_ERROR(Lib_NpWebApi, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI Func_6198D0C825E86319() {
    LOG_ERROR(Lib_NpWebApi, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI Func_61F2B9E8AB093743() {
    LOG_ERROR(Lib_NpWebApi, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI Func_6BC388E6113F0D44() {
    LOG_ERROR(Lib_NpWebApi, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI Func_7500F0C4F8DC2D16() {
    LOG_ERROR(Lib_NpWebApi, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI Func_75A03814C7E9039F() {
    LOG_ERROR(Lib_NpWebApi, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI Func_789D6026C521416E() {
    LOG_ERROR(Lib_NpWebApi, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI Func_7DED63D06399EFFF() {
    LOG_ERROR(Lib_NpWebApi, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI Func_7E55A2DCC03D395A() {
    LOG_ERROR(Lib_NpWebApi, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI Func_7E6C8F9FB86967F4() {
    LOG_ERROR(Lib_NpWebApi, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI Func_7F04B7D4A7D41E80() {
    LOG_ERROR(Lib_NpWebApi, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI Func_8E167252DFA5C957() {
    LOG_ERROR(Lib_NpWebApi, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI Func_95D0046E504E3B09() {
    LOG_ERROR(Lib_NpWebApi, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI Func_97284BFDA4F18FDF() {
    LOG_ERROR(Lib_NpWebApi, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI Func_99E32C1F4737EAB4() {
    LOG_ERROR(Lib_NpWebApi, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI Func_9CFF661EA0BCBF83() {
    LOG_ERROR(Lib_NpWebApi, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI Func_9EB0E1F467AC3B29() {
    LOG_ERROR(Lib_NpWebApi, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI Func_A2318FE6FBABFAA3() {
    LOG_ERROR(Lib_NpWebApi, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI Func_BA07A2E1BF7B3971() {
    LOG_ERROR(Lib_NpWebApi, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI Func_BD0803EEE0CC29A0() {
    LOG_ERROR(Lib_NpWebApi, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI Func_BE6F4E5524BB135F() {
    LOG_ERROR(Lib_NpWebApi, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI Func_C0D490EB481EA4D0() {
    LOG_ERROR(Lib_NpWebApi, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI Func_C175D392CA6D084A(WebApiCppUserCtx* self, s32 lib_ctx_id,
                                       const void* np_user) {
    if (self == nullptr || lib_ctx_id == -1 || np_user == nullptr) {
        return static_cast<s32>(0x80559e11);
    }
    if (self->user_ctx_id != -1) {
        return static_cast<s32>(0x80559e03);
    }
    return ORBIS_NP_WEBAPI_ERROR_NOT_SIGNED_IN;
}

s32 PS4_SYSV_ABI Func_CD0136AF165D2F2F() {
    LOG_ERROR(Lib_NpWebApi, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI Func_D1C0ADB7B52FEAB5() {
    LOG_ERROR(Lib_NpWebApi, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI Func_E324765D18EE4D12() {
    LOG_ERROR(Lib_NpWebApi, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI Func_E789F980D907B653() {
    LOG_ERROR(Lib_NpWebApi, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI Func_F9A32E8685627436() {
    LOG_ERROR(Lib_NpWebApi, "(STUBBED) called");
    return ORBIS_OK;
}

void RegisterNpWebApiInternalImports(HleModuleDefinition& module);

void RegisterLib(HleModuleDefinition& module) {
    RegisterNpWebApiInternalImports(module);
    module.AddLibrary("libSceNpWebApiCompat", 1, "libSceNpWebApi");
    module.AddLibrary("libSceNpWebApi", 1, "libSceNpWebApi");
    static std::once_flag cb_once;
    std::call_once(cb_once, [] {
        // Drain queued push events on the game's thread during sceNpCheckCallback, so
        // registered push-event callbacks fire on a guest thread (see DrainPushEvents).
        Libraries::Np::NpManager::RegisterNpCallback("npwebapi_push", DrainPushEvents);
    });

    auto& lib_compat = module.AddLibrary("libSceNpWebApiCompat", 1, "libSceNpWebApi");
    lib_compat.Export<&sceNpWebApiCreateContext>("x1Y7yiYSk7c");
    lib_compat.Export<&sceNpWebApiCreatePushEventFilter>("y5Ta5JCzQHY");
    lib_compat.Export<&sceNpWebApiCreateServicePushEventFilter>("sIFx734+xys");
    lib_compat.Export<&sceNpWebApiDeletePushEventFilter>("zE+R6Rcx3W0");
    lib_compat.Export<&sceNpWebApiDeleteServicePushEventFilter>("PfQ+f6ws764");
    lib_compat.Export<&sceNpWebApiRegisterExtdPushEventCallback>("vrM02A5Gy1M");
    lib_compat.Export<&sceNpWebApiRegisterNotificationCallback>("HVgWmGIOKdk");
    lib_compat.Export<&sceNpWebApiRegisterPushEventCallback>("PfSTDCgNMgc");
    lib_compat.Export<&sceNpWebApiRegisterServicePushEventCallback>("kJQJE0uKm5w");
    lib_compat.Export<&sceNpWebApiUnregisterNotificationCallback>("wjYEvo4xbcA");
    lib_compat.Export<&sceNpWebApiUnregisterPushEventCallback>("qK4o2656W4w");
    lib_compat.Export<&sceNpWebApiUnregisterServicePushEventCallback>("2edrkr0c-wg");

    auto& lib = module.AddLibrary("libSceNpWebApi", 1, "libSceNpWebApi");
    lib.Export<&sceNpWebApiAbortHandle>("WKcm4PeyJww");
    lib.Export<&sceNpWebApiAbortRequest>("JzhYTP2fG18");
    lib.Export<&sceNpWebApiAddHttpRequestHeader>("joRjtRXTFoc");
    lib.Export<&sceNpWebApiAddMultipartPart>("19KgfJXgM+U");
    lib.Export<&sceNpWebApiCheckTimeout>("gVNNyxf-1Sg");
    lib.Export<&sceNpWebApiClearAllUnusedConnection>("KQIkDGf80PQ");
    lib.Export<&sceNpWebApiClearUnusedConnection>("f-pgaNSd1zc");
    lib.Export<&sceNpWebApiCreateContext>("x1Y7yiYSk7c");
    lib.Export<&sceNpWebApiCreateContextA>("zk6c65xoyO0");
    lib.Export<&sceNpWebApiCreateExtdPushEventFilter>("M2BUB+DNEGE");
    lib.Export<&sceNpWebApiCreateHandle>("79M-JqvvGo0");
    lib.Export<&sceNpWebApiCreateMultipartRequest>("KBxgeNpoRIQ");
    lib.Export<&sceNpWebApiCreatePushEventFilter>("y5Ta5JCzQHY");
    lib.Export<&sceNpWebApiCreateRequest>("rdgs5Z1MyFw");
    lib.Export<&sceNpWebApiCreateServicePushEventFilter>("sIFx734+xys");
    lib.Export<&sceNpWebApiDeleteContext>("XUjdsSTTZ3U");
    lib.Export<&sceNpWebApiDeleteExtdPushEventFilter>("pfaJtb7SQ80");
    lib.Export<&sceNpWebApiDeleteHandle>("5Mn7TYwpl30");
    lib.Export<&sceNpWebApiDeletePushEventFilter>("zE+R6Rcx3W0");
    lib.Export<&sceNpWebApiDeleteRequest>("noQgleu+KLE");
    lib.Export<&sceNpWebApiDeleteServicePushEventFilter>("PfQ+f6ws764");
    lib.Export<&sceNpWebApiGetConnectionStats>("UJ8H+7kVQUE");
    lib.Export<&sceNpWebApiGetErrorCode>("2qSZ0DgwTsc");
    lib.Export<&sceNpWebApiGetHttpResponseHeaderValue>("VwJ5L0Higg0");
    lib.Export<&sceNpWebApiGetHttpResponseHeaderValueLength>("743ZzEBzlV8");
    lib.Export<&sceNpWebApiGetHttpStatusCode>("k210oKgP80Y");
    lib.Export<&sceNpWebApiGetMemoryPoolStats>("3OnubUs02UM");
    lib.Export<&sceNpWebApiInitialize>("G3AnLNdRBjE");
    lib.Export<&sceNpWebApiInitializeForPresence>("FkuwsD64zoQ");
    lib.Export<&sceNpWebApiIntCreateCtxIndExtdPushEventFilter>("c1pKoztonB8");
    lib.Export<&sceNpWebApiIntCreateRequest>("N2Jbx4tIaQ4");
    lib.Export<&sceNpWebApiIntCreateServicePushEventFilter>("TZSep4xB4EY");
    lib.Export<&sceNpWebApiIntInitialize>("8Vjplhyyc44");
    lib.Export<&sceNpWebApiIntRegisterServicePushEventCallback>("VjVukb2EWPc");
    lib.Export<&sceNpWebApiIntRegisterServicePushEventCallbackA>("sfq23ZVHVEw");
    lib.Export<&sceNpWebApiReadData>("CQtPRSF6Ds8");
    lib.Export<&sceNpWebApiRegisterExtdPushEventCallback>("vrM02A5Gy1M");
    lib.Export<&sceNpWebApiRegisterExtdPushEventCallbackA>("jhXKGQJ4egI");
    lib.Export<&sceNpWebApiRegisterNotificationCallback>("HVgWmGIOKdk");
    lib.Export<&sceNpWebApiRegisterPushEventCallback>("PfSTDCgNMgc");
    lib.Export<&sceNpWebApiRegisterServicePushEventCallback>("kJQJE0uKm5w");
    lib.Export<&sceNpWebApiSendMultipartRequest>("KCItz6QkeGs");
    lib.Export<&sceNpWebApiSendMultipartRequest2>("DsPOTEvSe7M");
    lib.Export<&sceNpWebApiSendRequest>("kVbL4hL3K7w");
    lib.Export<&sceNpWebApiSendRequest2>("KjNeZ-29ysQ");
    lib.Export<&sceNpWebApiSetHandleTimeout>("6g6q-g1i4XU");
    lib.Export<&sceNpWebApiSetMaxConnection>("gRiilVCvfAI");
    lib.Export<&sceNpWebApiSetMultipartContentType>("i0dr6grIZyc");
    lib.Export<&sceNpWebApiSetRequestTimeout>("qWcbJkBj1Lg");
    lib.Export<&sceNpWebApiTerminate>("asz3TtIqGF8");
    lib.Export<&sceNpWebApiUnregisterExtdPushEventCallback>("PqCY25FMzPs");
    lib.Export<&sceNpWebApiUnregisterNotificationCallback>("wjYEvo4xbcA");
    lib.Export<&sceNpWebApiUnregisterPushEventCallback>("qK4o2656W4w");
    lib.Export<&sceNpWebApiUnregisterServicePushEventCallback>("2edrkr0c-wg");
    lib.Export<&sceNpWebApiUtilityParseNpId>("or0e885BlXo");
    lib.Export<&sceNpWebApiVshInitialize>("uRsskUhAfnM");
    lib.Export<&Func_064C4ED1EDBEB9E8>("BkxO0e2+ueg");
    lib.Export<&Func_0783955D4E9563DA>("B4OVXU6VY9o");
    lib.Export<&Func_1A6D77F3FD8323A8>("Gm138-2DI6g");
    lib.Export<&Func_1E0693A26FE0F954>("HgaTom-g+VQ");
    lib.Export<&Func_24A9B5F1D77000CF>("JKm18ddwAM8");
    lib.Export<&Func_24AAA6F50E4C2361>("JKqm9Q5MI2E");
    lib.Export<&Func_24D8853D6B47FC79>("JNiFPWtH-Hk");
    lib.Export<&Func_279B3E9C7C4A9DC5>("J5s+nHxKncU");

    lib.Export<&Func_28461E29E9F8D697>("KEYeKen41pc");
    lib.Export<&Func_3C29624704FAB9E0>("PCliRwT6ueA");
    lib.Export<&Func_3F027804ED2EC11E>("PwJ4BO0uwR4");
    lib.Export<&Func_4066C94E782997CD>("QGbJTngpl80");
    lib.Export<&Func_47C85356815DBE90>("R8hTVoFdvpA");
    lib.Export<&Func_4FCE8065437E3B87>("T86AZUN+O4c");
    lib.Export<&Func_536280BE3DABB521>("U2KAvj2rtSE");
    lib.Export<&Func_57A0E1BC724219F3>("V6DhvHJCGfM");
    lib.Export<&Func_5819749C040B6637>("WBl0nAQLZjc");
    lib.Export<&Func_6198D0C825E86319>("YZjQyCXoYxk");
    lib.Export<&Func_61F2B9E8AB093743>("YfK56KsJN0M");
    lib.Export<&Func_6BC388E6113F0D44>("a8OI5hE-DUQ");
    lib.Export<&Func_7500F0C4F8DC2D16>("dQDwxPjcLRY");
    lib.Export<&Func_75A03814C7E9039F>("daA4FMfpA58");
    lib.Export<&Func_789D6026C521416E>("eJ1gJsUhQW4");
    lib.Export<&Func_7DED63D06399EFFF>("fe1j0GOZ7-8");
    lib.Export<&Func_7E55A2DCC03D395A>("flWi3MA9OVo");
    lib.Export<&Func_7E6C8F9FB86967F4>("fmyPn7hpZ-Q");
    lib.Export<&Func_7F04B7D4A7D41E80>("fwS31KfUHoA");
    lib.Export<&Func_8E167252DFA5C957>("jhZyUt+lyVc");
    lib.Export<&Func_95D0046E504E3B09>("ldAEblBOOwk");
    lib.Export<&Func_97284BFDA4F18FDF>("lyhL-aTxj98");
    lib.Export<&Func_99E32C1F4737EAB4>("meMsH0c36rQ");
    lib.Export<&Func_9CFF661EA0BCBF83>("nP9mHqC8v4M");
    lib.Export<&Func_9EB0E1F467AC3B29>("nrDh9GesOyk");
    lib.Export<&Func_A2318FE6FBABFAA3>("ojGP5vur+qM");
    lib.Export<&Func_BA07A2E1BF7B3971>("ugei4b97OXE");
    lib.Export<&Func_BD0803EEE0CC29A0>("vQgD7uDMKaA");
    lib.Export<&Func_BE6F4E5524BB135F>("vm9OVSS7E18");
    lib.Export<&Func_C0D490EB481EA4D0>("wNSQ60gepNA");
    lib.Export<&Func_C175D392CA6D084A>("wXXTksptCEo");
    lib.Export<&Func_CD0136AF165D2F2F>("zQE2rxZdLy8");
    lib.Export<&Func_D1C0ADB7B52FEAB5>("0cCtt7Uv6rU");
    lib.Export<&Func_E324765D18EE4D12>("4yR2XRjuTRI");
    lib.Export<&Func_E789F980D907B653>("54n5gNkHtlM");
    lib.Export<&Func_F9A32E8685627436>("+aMuhoVidDY");
};

} // namespace Libraries::Np::NpWebApi