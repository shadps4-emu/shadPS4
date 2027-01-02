// SPDX-FileCopyrightText: Copyright 2024-2027 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "common/logging.h"
#include "core/libraries/error_codes.h"
#include "core/libraries/libs.h"
#include "core/libraries/network/http.h"
#include "core/libraries/network/http2.h"

#include <map>
#include <mutex>

namespace Libraries::Http2 {

std::mutex g_http2_mutex;
std::map<s32, s32> requests_to_connections{};

s32 PS4_SYSV_ABI sceHttp2AbortRequest(s32 req_id) {
    LOG_ERROR(Lib_Http2, "(STUBBED) called");
    s32 result = Libraries::Http::sceHttpAbortRequest(req_id);
    if (result < 0) {
        LOG_ERROR(Lib_Http2, "Failed to get abort HTTP request, error = {:#x}", result);
    }
    return result;
}

s32 PS4_SYSV_ABI sceHttp2AddCookie() {
    LOG_ERROR(Lib_Http2, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceHttp2AddRequestHeader(s32 template_or_req_id, const char* name,
                                          const char* value, u32 mode) {
    LOG_ERROR(Lib_Http2, "(STUBBED) called");
    s32 result = Libraries::Http::sceHttpAddRequestHeader(template_or_req_id, name, value, mode);
    if (result < 0) {
        LOG_ERROR(Lib_Http2, "Failed to add HTTP response header, error = {:#x}", result);
    }
    return result;
}

s32 PS4_SYSV_ABI sceHttp2AuthCacheFlush() {
    LOG_ERROR(Lib_Http2, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceHttp2CookieExport() {
    LOG_ERROR(Lib_Http2, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceHttp2CookieFlush() {
    LOG_ERROR(Lib_Http2, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceHttp2CookieImport() {
    LOG_ERROR(Lib_Http2, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceHttp2CreateCookieBox() {
    LOG_ERROR(Lib_Http2, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceHttp2CreateRequestWithURL(s32 tmpl_id, const char* method, const char* url,
                                              u64 content_length) {
    LOG_ERROR(Lib_Http2, "(STUBBED) called");
    std::lock_guard<std::mutex> lock(g_http2_mutex);
    // Http1 has a connection thing to go through first
    s32 conn_id = Libraries::Http::sceHttpCreateConnectionWithURL(tmpl_id, url, true);
    if (conn_id < 0) {
        LOG_ERROR(Lib_Http2, "Failed to create HTTP connection, error = {:#x}", conn_id);
        return conn_id;
    }
    s32 req_id =
        Libraries::Http::sceHttpCreateRequestWithURL2(conn_id, method, url, content_length);
    if (req_id < 0) {
        LOG_ERROR(Lib_Http2, "Failed to create HTTP request, error = {:#x}", req_id);
        const s32 del_result = Libraries::Http::sceHttpDeleteConnection(conn_id);
        if (del_result < 0) {
            LOG_ERROR(Lib_Http2, "Failed to clean up HTTP connection {}, error = {:#x}", conn_id,
                      del_result);
        }
        return req_id;
    }
    requests_to_connections[req_id] = conn_id;
    return req_id;
}

s32 PS4_SYSV_ABI sceHttp2CreateTemplate(s32 ctx_id, const char* user_agent, s32 http_ver,
                                        s32 auto_proxy_conf) {
    LOG_ERROR(Lib_Http2, "(STUBBED) called");
    s32 tmpl_id =
        Libraries::Http::sceHttpCreateTemplate(ctx_id, user_agent, http_ver, auto_proxy_conf);
    if (tmpl_id < 0) {
        LOG_ERROR(Lib_Http2, "Failed to create HTTP template, error = {:#x}", tmpl_id);
    }
    return tmpl_id;
}

s32 PS4_SYSV_ABI sceHttp2DeleteCookieBox() {
    LOG_ERROR(Lib_Http2, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceHttp2DeleteRequest(s32 req_id) {
    LOG_ERROR(Lib_Http2, "(STUBBED) called");
    std::lock_guard<std::mutex> lock(g_http2_mutex);
    const s32 result = Libraries::Http::sceHttpDeleteRequest(req_id);
    if (result < 0) {
        LOG_ERROR(Lib_Http2, "Failed to delete HTTP request, error = {:#x}", result);
        return result;
    }
    const auto it = requests_to_connections.find(req_id);
    if (it == requests_to_connections.end()) {
        LOG_DEBUG(Lib_Http2, "No connection tracked for request {}", req_id);
        return ORBIS_OK;
    }
    const s32 conn_id = it->second;
    requests_to_connections.erase(it);

    const s32 conn_result = Libraries::Http::sceHttpDeleteConnection(conn_id);
    if (conn_result < 0) {

        LOG_ERROR(Lib_Http2, "Failed to delete HTTP connection, error = {:#x}", conn_result);
        return conn_result;
    }
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceHttp2DeleteTemplate(s32 tmpl_id) {
    LOG_ERROR(Lib_Http2, "(STUBBED) called");
    s32 result = Libraries::Http::sceHttpDeleteTemplate(tmpl_id);
    if (result < 0) {
        LOG_ERROR(Lib_Http2, "Failed to delete HTTP template, error = {:#x}", result);
    }
    return result;
}

s32 PS4_SYSV_ABI sceHttp2GetAllResponseHeaders(s32 req_id, char** header, u64* header_size) {
    LOG_ERROR(Lib_Http2, "(STUBBED) called");
    s32 result = Libraries::Http::sceHttpGetAllResponseHeaders(req_id, header, header_size);
    if (result < 0) {
        LOG_ERROR(Lib_Http2, "Failed to get HTTP response headers, error = {:#x}", result);
    }
    return result;
}

s32 PS4_SYSV_ABI sceHttp2GetAuthEnabled() {
    LOG_ERROR(Lib_Http2, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceHttp2GetAutoRedirect() {
    LOG_ERROR(Lib_Http2, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceHttp2GetCookie() {
    LOG_ERROR(Lib_Http2, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceHttp2GetCookieBox() {
    LOG_ERROR(Lib_Http2, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceHttp2GetCookieStats() {
    LOG_ERROR(Lib_Http2, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceHttp2GetMemoryPoolStats() {
    LOG_ERROR(Lib_Http2, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceHttp2GetResponseContentLength(s32 req_id, s32* result, u64* content_length) {
    LOG_ERROR(Lib_Http2, "(STUBBED) called");
    s32 res = Libraries::Http::sceHttpGetResponseContentLength(
        req_id, reinterpret_cast<int*>(result), content_length);
    if (res < 0) {
        LOG_ERROR(Lib_Http2, "Failed to get HTTP response content length, error = {:#x}", res);
    }
    return res;
}

s32 PS4_SYSV_ABI sceHttp2GetStatusCode(s32 req_id, s32* status_code) {
    LOG_ERROR(Lib_Http2, "(STUBBED) called");
    s32 result = Libraries::Http::sceHttpGetStatusCode(req_id, status_code);
    if (result < 0) {
        LOG_ERROR(Lib_Http2, "Failed to get HTTP status code, error = {:#x}", result);
    }
    return result;
}

s32 PS4_SYSV_ABI sceHttp2Init(s32 net_id, s32 ssl_id, u64 pool_size, s32 max_requests) {
    LOG_ERROR(Lib_Http2, "(DUMMY) called");
    s32 ctx_id = Libraries::Http::sceHttpInit(net_id, ssl_id, pool_size);
    if (ctx_id < 0) {
        LOG_ERROR(Lib_Http2, "Failed to init HTTP context, error = {:#x}", ctx_id);
    }
    return ctx_id;
}

s32 PS4_SYSV_ABI sceHttp2ReadData(s32 req_id, void* data, u64 size) {
    LOG_ERROR(Lib_Http2, "(STUBBED) called");
    s32 result = Libraries::Http::sceHttpReadData(req_id, data, size);
    if (result < 0) {
        LOG_ERROR(Lib_Http2, "Failed to read HTTP data, error = {:#x}", result);
    }
    return result;
}

s32 PS4_SYSV_ABI sceHttp2ReadDataAsync() {
    LOG_ERROR(Lib_Http2, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceHttp2RedirectCacheFlush() {
    LOG_ERROR(Lib_Http2, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceHttp2RemoveRequestHeader() {
    LOG_ERROR(Lib_Http2, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceHttp2SendRequest(s32 req_id, const void* data, u64 size) {
    LOG_ERROR(Lib_Http2, "(STUBBED) called");
    s32 result = Libraries::Http::sceHttpSendRequest(req_id, data, size);
    if (result < 0) {
        LOG_ERROR(Lib_Http2, "Failed to send HTTP request, error = {:#x}", result);
    }
    return result;
}

s32 PS4_SYSV_ABI sceHttp2SendRequestAsync() {
    LOG_ERROR(Lib_Http2, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceHttp2SetAuthEnabled() {
    LOG_ERROR(Lib_Http2, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceHttp2SetAuthInfoCallback() {
    LOG_ERROR(Lib_Http2, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceHttp2SetAutoRedirect() {
    LOG_ERROR(Lib_Http2, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceHttp2SetConnectionWaitTimeOut() {
    LOG_ERROR(Lib_Http2, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceHttp2SetConnectTimeOut() {
    LOG_ERROR(Lib_Http2, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceHttp2SetCookieBox() {
    LOG_ERROR(Lib_Http2, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceHttp2SetCookieMaxNum() {
    LOG_ERROR(Lib_Http2, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceHttp2SetCookieMaxNumPerDomain() {
    LOG_ERROR(Lib_Http2, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceHttp2SetCookieMaxSize() {
    LOG_ERROR(Lib_Http2, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceHttp2SetCookieRecvCallback() {
    LOG_ERROR(Lib_Http2, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceHttp2SetCookieSendCallback() {
    LOG_ERROR(Lib_Http2, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceHttp2SetInflateGZIPEnabled() {
    LOG_ERROR(Lib_Http2, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceHttp2SetMinSslVersion() {
    LOG_ERROR(Lib_Http2, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceHttp2SetPreSendCallback(s32 template_id, OrbisHttp2PreSendCallback cb_func,
                                            void* user_arg) {
    LOG_ERROR(Lib_Http2, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceHttp2SetRecvTimeOut() {
    LOG_ERROR(Lib_Http2, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceHttp2SetRedirectCallback() {
    LOG_ERROR(Lib_Http2, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceHttp2SetRequestContentLength(s32 req_id, u64 content_length) {
    LOG_ERROR(Lib_Http2, "(STUBBED) called");
    s32 result = Libraries::Http::sceHttpSetRequestContentLength(req_id, content_length);
    if (result < 0) {
        LOG_ERROR(Lib_Http2, "Failed to set HTTP request content length, error = {:#x}", result);
    }
    return result;
}

s32 PS4_SYSV_ABI sceHttp2SetResolveRetry() {
    LOG_ERROR(Lib_Http2, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceHttp2SetResolveTimeOut() {
    LOG_ERROR(Lib_Http2, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceHttp2SetSendTimeOut() {
    LOG_ERROR(Lib_Http2, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceHttp2SetSslCallback() {
    LOG_ERROR(Lib_Http2, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceHttp2SetTimeOut() {
    LOG_ERROR(Lib_Http2, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceHttp2SslDisableOption() {
    LOG_ERROR(Lib_Http2, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceHttp2SslEnableOption() {
    LOG_ERROR(Lib_Http2, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceHttp2Term(s32 ctx_id) {
    LOG_ERROR(Lib_Http2, "(STUBBED) called ctx_id={}", ctx_id);
    const s32 result = Libraries::Http::sceHttpTerm(ctx_id);
    if (result < 0) {
        LOG_ERROR(Lib_Http2, "Failed to terminate HTTP context {}, error = {:#x}", ctx_id, result);
    }
    return result;
}

s32 PS4_SYSV_ABI sceHttp2WaitAsync() {
    LOG_ERROR(Lib_Http2, "(STUBBED) called");
    return ORBIS_OK;
}

void RegisterLib(HleModuleDefinition& module) {
    auto& lib = module.AddLibrary("libSceHttp2", 1, "libSceHttp2");
    lib.Export<&sceHttp2AbortRequest>("IZ-qjhRqvjk");
    lib.Export<&sceHttp2AddCookie>("flPxnowtvWY");
    lib.Export<&sceHttp2AddRequestHeader>("nrPfOE8TQu0");
    lib.Export<&sceHttp2AuthCacheFlush>("WeuDjj5m4YU");
    lib.Export<&sceHttp2CookieExport>("JlFGR4v50Kw");
    lib.Export<&sceHttp2CookieFlush>("5VlQSzXW-SQ");
    lib.Export<&sceHttp2CookieImport>("B5ibZI5UlzU");
    lib.Export<&sceHttp2CreateCookieBox>("N4UfjvWJsMw");
    lib.Export<&sceHttp2CreateRequestWithURL>("mmyOCxQMVYQ");
    lib.Export<&sceHttp2CreateTemplate>("+wCt7fCijgk");
    lib.Export<&sceHttp2DeleteCookieBox>("O9ync3F-JVI");
    lib.Export<&sceHttp2DeleteRequest>("c8D9qIjo8EY");
    lib.Export<&sceHttp2DeleteTemplate>("pDom5-078DA");
    lib.Export<&sceHttp2GetAllResponseHeaders>("-rdXUi2XW90");
    lib.Export<&sceHttp2GetAuthEnabled>("m-OL13q8AI8");
    lib.Export<&sceHttp2GetAutoRedirect>("od5QCZhZSfw");
    lib.Export<&sceHttp2GetCookie>("GQFGj0rYX+A");
    lib.Export<&sceHttp2GetCookieBox>("IX23slKvtQI");
    lib.Export<&sceHttp2GetCookieStats>("eij7UzkUqK8");
    lib.Export<&sceHttp2GetMemoryPoolStats>("otUQuZa-mv0");
    lib.Export<&sceHttp2GetResponseContentLength>("o0DBQpFE13o");
    lib.Export<&sceHttp2GetStatusCode>("9XYJwCf3lEA");
    lib.Export<&sceHttp2Init>("3JCe3lCbQ8A");
    lib.Export<&sceHttp2ReadData>("QygCNNmbGss");
    lib.Export<&sceHttp2ReadDataAsync>("bGN-6zbo7ms");
    lib.Export<&sceHttp2RedirectCacheFlush>("klwUy2Wg+q8");
    lib.Export<&sceHttp2RemoveRequestHeader>("jHdP0CS4ZlA");
    lib.Export<&sceHttp2SendRequest>("rbqZig38AT8");
    lib.Export<&sceHttp2SendRequestAsync>("A+NVAFu4eCg");
    lib.Export<&sceHttp2SetAuthEnabled>("jjFahkBPCYs");
    lib.Export<&sceHttp2SetAuthInfoCallback>("Wwj6HbB2mOo");
    lib.Export<&sceHttp2SetAutoRedirect>("b9AvoIaOuHI");
    lib.Export<&sceHttp2SetConnectionWaitTimeOut>("n8hMLe31OPA");
    lib.Export<&sceHttp2SetConnectTimeOut>("-HIO4VT87v8");
    lib.Export<&sceHttp2SetCookieBox>("jrVHsKCXA0g");
    lib.Export<&sceHttp2SetCookieMaxNum>("mPKVhQqh2Es");
    lib.Export<&sceHttp2SetCookieMaxNumPerDomain>("o7+WXe4WadE");
    lib.Export<&sceHttp2SetCookieMaxSize>("6a0N6GPD7RM");
    lib.Export<&sceHttp2SetCookieRecvCallback>("zdtXKn9X7no");
    lib.Export<&sceHttp2SetCookieSendCallback>("McYmUpQ3-DY");
    lib.Export<&sceHttp2SetInflateGZIPEnabled>("uRosf8GQbHQ");
    lib.Export<&sceHttp2SetMinSslVersion>("09tk+kIA1Ns");
    lib.Export<&sceHttp2SetPreSendCallback>("UL4Fviw+IAM");
    lib.Export<&sceHttp2SetRecvTimeOut>("izvHhqgDt44");
    lib.Export<&sceHttp2SetRedirectCallback>("BJgi0CH7al4");
    lib.Export<&sceHttp2SetRequestContentLength>("FSAFOzi0FpM");
    lib.Export<&sceHttp2SetResolveRetry>("Gcjh+CisAZM");
    lib.Export<&sceHttp2SetResolveTimeOut>("ACjtE27aErY");
    lib.Export<&sceHttp2SetSendTimeOut>("XPtW45xiLHk");
    lib.Export<&sceHttp2SetSslCallback>("YrWX+DhPHQY");
    lib.Export<&sceHttp2SetTimeOut>("VYMxTcBqSE0");
    lib.Export<&sceHttp2SslDisableOption>("B37SruheQ5Y");
    lib.Export<&sceHttp2SslEnableOption>("EWcwMpbr5F8");
    lib.Export<&sceHttp2Term>("YiBUtz-pGkc");
    lib.Export<&sceHttp2WaitAsync>("MOp-AUhdfi8");
};

} // namespace Libraries::Http2