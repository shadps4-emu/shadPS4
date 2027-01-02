// SPDX-FileCopyrightText: Copyright 2024-2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <mutex>
#include <string>
#include <utility>
#include <vector>
#include "common/types.h"
#include "core/libraries/network/ssl.h"

namespace Libraries {
struct HleModuleDefinition;
}

namespace Libraries::Http {

enum OrbisHttpNBEvents : u32 {
    ORBIS_HTTP_NB_EVENT_IN = 0x00000001U,           // Ready to receive (response data available).
    ORBIS_HTTP_NB_EVENT_OUT = 0x00000002U,          // Ready to send.
    ORBIS_HTTP_NB_EVENT_SOCK_ERR = 0x00000008U,     // Socket-level error during send/recv.
    ORBIS_HTTP_NB_EVENT_HUP = 0x00000010U,          // Request interrupted by the application.
    ORBIS_HTTP_NB_EVENT_RESOLVED = 0x00010000U,     // DNS resolution completed.
    ORBIS_HTTP_NB_EVENT_RESOLVER_ERR = 0x00020000U, // DNS resolution failed.
};

enum OrbisHttpsFlags : u32 {
    ORBIS_HTTPS_FLAG_SERVER_VERIFY = 0x01,
    ORBIS_HTTPS_FLAG_CLIENT_VERIFY = 0x02,
    ORBIS_HTTPS_FLAG_CN_CHECK = 0x04,
    ORBIS_HTTPS_FLAG_NOT_AFTER_CHECK = 0x08,
    ORBIS_HTTPS_FLAG_NOT_BEFORE_CHECK = 0x10,
    ORBIS_HTTPS_FLAG_KNOWN_CA_CHECK = 0x20,
    ORBIS_HTTPS_FLAG_SESSION_REUSE = 0x40,
    ORBIS_HTTPS_FLAG_SNI = 0x80,
};

// Used as the initial value of HttpSettings::ssl_flags.
constexpr u32 ORBIS_HTTPS_FLAG_SDK_DEFAULT = ORBIS_HTTPS_FLAG_SERVER_VERIFY |
                                             ORBIS_HTTPS_FLAG_CN_CHECK |
                                             ORBIS_HTTPS_FLAG_KNOWN_CA_CHECK | ORBIS_HTTPS_FLAG_SNI;

// Validation masks consumed by sceHttpsEnableOption / sceHttpsDisableOption
constexpr u32 ORBIS_HTTPS_FLAG_PUBLIC_VALID = 0x000020ff;
constexpr u32 ORBIS_HTTPS_FLAG_PRIVATE_VALID = 0x00002dff;

enum OrbisHttpMethod : s32 {
    ORBIS_HTTP_METHOD_GET = 0,
    ORBIS_HTTP_METHOD_POST = 1,
    ORBIS_HTTP_METHOD_HEAD = 2,
    ORBIS_HTTP_METHOD_OPTIONS = 3,
    ORBIS_HTTP_METHOD_PUT = 4,
    ORBIS_HTTP_METHOD_DELETE = 5,
    ORBIS_HTTP_METHOD_TRACE = 6,
    ORBIS_HTTP_METHOD_CONNECT = 7,
    ORBIS_HTTP_METHOD_CUSTOM = 8,
};

// mode argument for sceHttpAddRequestHeader.
enum OrbisHttpHeaderModes : s32 {
    ORBIS_HTTP_HEADER_OVERWRITE = 0,
    ORBIS_HTTP_HEADER_ADD = 1,
};

enum OrbisUriBuild : s32 {
    ORBIS_HTTP_URI_BUILD_WITH_SCHEME = 0x01,
    ORBIS_HTTP_URI_BUILD_WITH_HOSTNAME = 0x02,
    ORBIS_HTTP_URI_BUILD_WITH_PORT = 0x04,
    ORBIS_HTTP_URI_BUILD_WITH_PATH = 0x08,
    ORBIS_HTTP_URI_BUILD_WITH_USERNAME = 0x10,
    ORBIS_HTTP_URI_BUILD_WITH_PASSWORD = 0x20,
    ORBIS_HTTP_URI_BUILD_WITH_QUERY = 0x40,
    ORBIS_HTTP_URI_BUILD_WITH_FRAGMENT = 0x80
};

struct OrbisHttpUriElement {
    bool opaque;
    char* scheme;
    char* username;
    char* password;
    char* hostname;
    char* path;
    char* query;
    char* fragment;
    u16 port;
    u8 reserved[10];
};

struct HttpRequestInternal {
    int state;          // +0x20
    int errorCode;      // +0x28
    int httpStatusCode; // +0x20C
    std::mutex m_mutex;
};

// Memory pool statistics
struct OrbisHttpMemoryPoolStats {
    u64 poolSize;
    u64 maxInuseSize;
    u64 currentInuseSize;
    s32 reserved;
};

// Cookie statistics
struct OrbisHttpCookieStats {
    u64 currentInuseSize;
    u32 currentInuseNum;
    u64 maxInuseSize;
    u32 maxInuseNum;
    u32 removedNum;
    s32 reserved;
};

using OrbisHttpEpollHandle = void*;

// Non-blocking event reported by sceHttpWaitRequest.
struct OrbisHttpNBEvent {
    u32 events;
    u32 eventDetail;
    int id;
    void* userArg;
};

// Callbacks
using OrbisHttpAuthInfoCallback = int(PS4_SYSV_ABI*)(int request, int authType, const char* realm,
                                                     char* username, char* password,
                                                     int isNeedEntity, u8** entityBody,
                                                     u64* entitySize, int* isSave, void* userArg);

using OrbisHttpRedirectCallback = int(PS4_SYSV_ABI*)(int request, s32 statusCode, s32* method,
                                                     const char* location, void* userArg);

using OrbisHttpRequestStatusCallback = void(PS4_SYSV_ABI*)(int request, int requestStatus,
                                                           void* userArg);

using OrbisHttpCookieRecvCallback = int(PS4_SYSV_ABI*)(int request, const char* url,
                                                       const char* cookieHeader, u64 headerLen,
                                                       void* userArg);

using OrbisHttpCookieSendCallback = int(PS4_SYSV_ABI*)(int request, const char* url,
                                                       const char* cookieHeader, void* userArg);

using OrbisHttpsCallback = int(PS4_SYSV_ABI*)(int libsslCtxId, u32 verifyErr, void* const sslCert[],
                                              int certNum, void* userArg);

using OrbisHttpsCaList = Libraries::Ssl::OrbisSslCaList;

// Functions
int PS4_SYSV_ABI sceHttpAddCookie(int libhttpCtxId, const char* url, const char* cookie,
                                  u64 cookieLength);
int PS4_SYSV_ABI sceHttpAddQuery();
int PS4_SYSV_ABI sceHttpAddRequestHeaderRaw();
int PS4_SYSV_ABI sceHttpAuthCacheExport();
int PS4_SYSV_ABI sceHttpAuthCacheFlush(int libhttpCtxId);
int PS4_SYSV_ABI sceHttpAuthCacheImport();
int PS4_SYSV_ABI sceHttpCacheRedirectedConnectionEnabled(int id, int isEnable);
int PS4_SYSV_ABI sceHttpCookieExport(int libhttpCtxId, void* buffer, u64 bufferSize,
                                     u64* exportSize);
int PS4_SYSV_ABI sceHttpCookieFlush(int libhttpCtxId);
int PS4_SYSV_ABI sceHttpCookieImport(int libhttpCtxId, const void* buffer, u64 bufferSize);
int PS4_SYSV_ABI sceHttpCreateConnection(int tmplId, const char* serverName, const char* scheme,
                                         u16 port, int isEnableKeepalive);
int PS4_SYSV_ABI sceHttpCreateConnectionWithURL(int tmplId, const char* url, bool enableKeepalive);
int PS4_SYSV_ABI sceHttpCreateRequest(int connId, int method, const char* path, u64 contentLength);
int PS4_SYSV_ABI sceHttpCreateRequestWithURL(int connId, s32 method, const char* url,
                                             u64 contentLength);
int PS4_SYSV_ABI sceHttpCreateTemplate(int libhttpCtxId, const char* userAgent, int httpVer,
                                       int isAutoProxyConf);
int PS4_SYSV_ABI sceHttpDbgEnableProfile();
int PS4_SYSV_ABI sceHttpDbgGetConnectionStat();
int PS4_SYSV_ABI sceHttpDbgGetRequestStat();
int PS4_SYSV_ABI sceHttpDbgSetPrintf();
int PS4_SYSV_ABI sceHttpDbgShowConnectionStat();
int PS4_SYSV_ABI sceHttpDbgShowMemoryPoolStat();
int PS4_SYSV_ABI sceHttpDbgShowRequestStat();
int PS4_SYSV_ABI sceHttpDbgShowStat();
int PS4_SYSV_ABI sceHttpGetAuthEnabled(int id, int* isEnable);
int PS4_SYSV_ABI sceHttpGetConnectionStat();
int PS4_SYSV_ABI sceHttpGetCookie(int libhttpCtxId, const char* url, char* cookie, u64* required,
                                  u64 prepared, int isSecure);
int PS4_SYSV_ABI sceHttpGetCookieEnabled(int id, int* isEnable);
int PS4_SYSV_ABI sceHttpGetCookieStats(int libhttpCtxId, OrbisHttpCookieStats* stats);
int PS4_SYSV_ABI sceHttpGetEpollId();
int PS4_SYSV_ABI sceHttpGetMemoryPoolStats(int libhttpCtxId, OrbisHttpMemoryPoolStats* currentStat);
int PS4_SYSV_ABI sceHttpGetRegisteredCtxIds();
int PS4_SYSV_ABI sceHttpInit(int libnetMemId, int libsslCtxId, u64 poolSize);
int PS4_SYSV_ABI sceHttpRedirectCacheFlush(int libhttpCtxId);
int PS4_SYSV_ABI sceHttpRequestGetAllHeaders();
int PS4_SYSV_ABI sceHttpSendRequest(int reqId, const void* postData, u64 size);
int PS4_SYSV_ABI sceHttpSetAuthEnabled(int id, int isEnable);
int PS4_SYSV_ABI sceHttpSetAuthInfoCallback(int id, OrbisHttpAuthInfoCallback cbfunc,
                                            void* userArg);
int PS4_SYSV_ABI sceHttpSetChunkedTransferEnabled(int id, int isEnable);
int PS4_SYSV_ABI sceHttpSetCookieEnabled(int id, int isEnable);
int PS4_SYSV_ABI sceHttpSetCookieMaxNum(int libhttpCtxId, u32 num);
int PS4_SYSV_ABI sceHttpSetCookieMaxNumPerDomain(int libhttpCtxId, u32 num);
int PS4_SYSV_ABI sceHttpSetCookieMaxSize(int libhttpCtxId, u32 size);
int PS4_SYSV_ABI sceHttpSetCookieRecvCallback(int id, OrbisHttpCookieRecvCallback cbfunc,
                                              void* userArg);
int PS4_SYSV_ABI sceHttpSetCookieSendCallback(int id, OrbisHttpCookieSendCallback cbfunc,
                                              void* userArg);
int PS4_SYSV_ABI sceHttpSetCookieTotalMaxSize(int libhttpCtxId, u32 size);
int PS4_SYSV_ABI sceHttpSetDefaultAcceptEncodingGZIPEnabled(int libhttpCtxId, int isEnable);
int PS4_SYSV_ABI sceHttpSetDelayBuildRequestEnabled(int id, int isEnable);
int PS4_SYSV_ABI sceHttpSetEpoll(int id, OrbisHttpEpollHandle eh, void* userArg);
int PS4_SYSV_ABI sceHttpSetEpollId();
int PS4_SYSV_ABI sceHttpSetHttp09Enabled(int id, int isEnable);
int PS4_SYSV_ABI sceHttpSetPolicyOption();
int PS4_SYSV_ABI sceHttpSetPriorityOption();
int PS4_SYSV_ABI sceHttpSetRedirectCallback(int id, OrbisHttpRedirectCallback cbfunc,
                                            void* userArg);
int PS4_SYSV_ABI sceHttpSetRequestStatusCallback(int id, OrbisHttpRequestStatusCallback cbfunc,
                                                 void* userArg);
int PS4_SYSV_ABI sceHttpSetSocketCreationCallback();
int PS4_SYSV_ABI sceHttpsFreeCaList(int libhttpCtxId, OrbisHttpsCaList* caList);
int PS4_SYSV_ABI sceHttpsGetCaList(int httpCtxId, OrbisHttpsCaList* list);
int PS4_SYSV_ABI sceHttpsGetSslError(int id, int* errNum, u32* detail);
int PS4_SYSV_ABI sceHttpsLoadCert(int libhttpCtxId, int caCertNum, const void** caList,
                                  const void* cert, const void* privKey);
int PS4_SYSV_ABI sceHttpsSetMinSslVersion(int id, int version);
int PS4_SYSV_ABI sceHttpsSetSslCallback(int id, OrbisHttpsCallback cbfunc, void* userArg);
int PS4_SYSV_ABI sceHttpsSetSslVersion(int id, int version);
int PS4_SYSV_ABI sceHttpsUnloadCert(int libhttpCtxId);
int PS4_SYSV_ABI sceHttpWaitRequest(OrbisHttpEpollHandle eh, OrbisHttpNBEvent* nbev, int maxevents,
                                    int timeout);
int PS4_SYSV_ABI sceHttpUriCopy();
//***********************************
// Init/Terminate functions
//***********************************
int PS4_SYSV_ABI sceHttpTerm(int libhttpCtxId);
//***********************************
// Misc functions
//***********************************
int PS4_SYSV_ABI sceHttpSetRecvBlockSize(int id, u32 blockSize);
int PS4_SYSV_ABI sceHttpSetProxy(int id, int httpProxyConf, int wlanProxyConf, const char* host,
                                 u16 port);
int PS4_SYSV_ABI sceHttpGetAcceptEncodingGZIPEnabled(int id, int* isEnable);
int PS4_SYSV_ABI sceHttpSetDefaultAcceptEncodingGZIPEnabled(int libhttpCtxId, int isEnable);
int PS4_SYSV_ABI sceHttpSetAcceptEncodingGZIPEnabled(int id, int isEnable);
//***********************************
// Non-blocking processing functions
//***********************************
int PS4_SYSV_ABI sceHttpCreateEpoll(int libhttpCtxId, OrbisHttpEpollHandle* eh);
int PS4_SYSV_ABI sceHttpDestroyEpoll(int libhttpCtxId, OrbisHttpEpollHandle eh);
int PS4_SYSV_ABI sceHttpGetEpoll(int id, OrbisHttpEpollHandle* eh, void** userArg);
int PS4_SYSV_ABI sceHttpUnsetEpoll(int id);
int PS4_SYSV_ABI sceHttpAbortWaitRequest(OrbisHttpEpollHandle eh);
int PS4_SYSV_ABI sceHttpGetNonblock(int id, int* isEnable);
int PS4_SYSV_ABI sceHttpSetNonblock(int id, int isEnable);
int PS4_SYSV_ABI sceHttpTryGetNonblock(int id, int* isEnable);
int PS4_SYSV_ABI sceHttpTrySetNonblock(int id, int isEnable);
//***********************************
// Http Communication functions
//***********************************
int PS4_SYSV_ABI sceHttpReadData(s32 reqId, void* data, u64 size);
int PS4_SYSV_ABI sceHttpAbortRequest(int reqId);
int PS4_SYSV_ABI sceHttpAbortRequestForce(int reqId);
//***********************************
// Https Option setting functions
//***********************************
int PS4_SYSV_ABI sceHttpsDisableOption(int id, u32 sslFlags);
int PS4_SYSV_ABI sceHttpsDisableOptionPrivate(int id, u32 sslFlags);
int PS4_SYSV_ABI sceHttpsEnableOption(int id, u32 sslFlags);
int PS4_SYSV_ABI sceHttpsEnableOptionPrivate(int id, u32 sslFlags);
//***********************************
// Response Information functions
//***********************************
int PS4_SYSV_ABI sceHttpSetResolveTimeOut(int id, u32 usec);
int PS4_SYSV_ABI sceHttpSetResponseHeaderMaxSize(int id, u64 headerSize);
int PS4_SYSV_ABI sceHttpGetAllResponseHeaders(int reqId, char** header, u64* headerSize);
int PS4_SYSV_ABI sceHttpGetResponseContentLength(int reqId, int* result, u64* contentLength);
int PS4_SYSV_ABI sceHttpGetStatusCode(int reqId, int* statusCode);
int PS4_SYSV_ABI sceHttpSetInflateGZIPEnabled(int id, int isEnable);
//***********************************
// Http Header setting functions
//***********************************
int PS4_SYSV_ABI sceHttpAddRequestHeader(int id, const char* name, const char* value, s32 mode);
int PS4_SYSV_ABI sceHttpRemoveRequestHeader(int id, const char* name);
int PS4_SYSV_ABI sceHttpSetRequestContentLength(int id, u64 contentLength);
//***********************************
// Redirection setting functions
//***********************************
int PS4_SYSV_ABI sceHttpGetAutoRedirect(int id, int* isEnable);
int PS4_SYSV_ABI sceHttpSetAutoRedirect(int id, int isEnable);
//***********************************
// Timeout settting functions
//***********************************
int PS4_SYSV_ABI sceHttpSetResolveRetry(int id, int retry);
int PS4_SYSV_ABI sceHttpSetConnectTimeOut(int id, u32 usec);
int PS4_SYSV_ABI sceHttpSetSendTimeOut(int id, u32 usec);
int PS4_SYSV_ABI sceHttpSetRecvTimeOut(int id, u32 usec);
//***********************************
// Connection functions
//***********************************
int PS4_SYSV_ABI sceHttpDeleteConnection(int connId);
//***********************************
// Template functions
//***********************************
int PS4_SYSV_ABI sceHttpDeleteTemplate(int tmplId);
//***********************************
// Request functions
//***********************************
int PS4_SYSV_ABI sceHttpDeleteRequest(int reqId);
int PS4_SYSV_ABI sceHttpCreateRequest2(int connId, const char* method, const char* path,
                                       u64 contentLength);
int PS4_SYSV_ABI sceHttpCreateRequestWithURL2(int connId, const char* method, const char* url,
                                              u64 contentLength);
//***********************************
// Error Obtainment functions
//***********************************
int PS4_SYSV_ABI sceHttpGetLastErrno(int reqId, int* errNum);
//***********************************
// HTTP Header Parsing functions
//***********************************
int PS4_SYSV_ABI sceHttpParseStatusLine(const char* statusLine, u64 lineLen, int32_t* httpMajorVer,
                                        int32_t* httpMinorVer, int32_t* responseCode,
                                        const char** reasonPhrase, u64* phraseLen);
int PS4_SYSV_ABI sceHttpParseResponseHeader(const char* header, u64 headerLen, const char* fieldStr,
                                            const char** fieldValue, u64* valueLen);
//***********************************
// URI functions
//***********************************
int PS4_SYSV_ABI sceHttpUriBuild(char* out, u64* require, u64 prepare,
                                 const OrbisHttpUriElement* srcElement, u32 option);
int PS4_SYSV_ABI sceHttpUriEscape(char* out, u64* require, u64 prepare, const char* in);
int PS4_SYSV_ABI sceHttpUriMerge(char* mergedUrl, char* url, char* relativeUri, u64* require,
                                 u64 prepare, u32 option);
int PS4_SYSV_ABI sceHttpUriParse(OrbisHttpUriElement* out, const char* srcUri, void* pool,
                                 u64* require, u64 prepare);
int PS4_SYSV_ABI sceHttpUriSweepPath(char* dst, const char* src, u64 srcSize);
int PS4_SYSV_ABI sceHttpUriUnescape(char* out, u64* require, u64 prepare, const char* in);

struct HttpTlsConfig {
    u32 ssl_flags{ORBIS_HTTPS_FLAG_SDK_DEFAULT};
    int libssl_ctx_id{0};
    bool ctx_loaded_certs{false};
    std::vector<std::vector<u8>> ca_certs_der;
    std::vector<u8> client_cert_der;
    std::vector<u8> client_key_der;
    int min_ssl_version{0};
    int ssl_version{0};
    OrbisHttpsCallback ssl_cb{nullptr};
    void* ssl_user_arg{nullptr};
    OrbisHttpRedirectCallback redirect_cb{nullptr};
    void* redirect_user_arg{nullptr};
    OrbisHttpAuthInfoCallback auth_info_cb{nullptr};
    void* auth_info_user_arg{nullptr};
    bool auth_enabled{true};
    bool auto_redirect{true};
    bool inflate_gzip{true};
    bool accept_encoding_gzip{false};
    bool cache_redirected_connection{true};
    u32 connect_timeout_us{0};
    u32 send_timeout_us{0};
    u32 recv_timeout_us{0};
    u32 resolve_timeout_us{0};
    s32 resolve_retry{0};
    std::string proxy_host;
    u16 proxy_port{0};
    std::string proxy_username;
    std::string proxy_password;
    std::string server_name;
};

u64 GetRequestContentLength(int reqId);
void SetRequestProxyCredentials(int id, std::string host, u16 port, std::string username,
                                std::string password);
bool GetRequestEffectiveUrl(int reqId, std::string& out_url);
s32 WaitForRequestCompletion(int reqId);
bool GetRequestResponseData(int reqId, std::string& out_trailers_blob,
                            std::vector<std::pair<std::string, std::string>>& out_set_cookies,
                            bool& out_was_gzip, bool& out_inflate_gzip);
void GetTemplateOrRequestTlsSettings(int id, HttpTlsConfig& out_tls,
                                     std::vector<std::pair<std::string, std::string>>& out_headers,
                                     std::string& out_user_agent);
void ConfigureLibreSslContext(void* ssl_ctx, const HttpTlsConfig& tls);
bool GetRequestDispatchConfig(int reqId, int& out_ctx_id, int& out_tmpl_id, int& out_method,
                              std::string& out_method_str, std::string& out_scheme,
                              std::string& out_host, u16& out_port, std::string& out_path,
                              std::string& out_content_type,
                              std::vector<std::pair<std::string, std::string>>& out_headers,
                              HttpTlsConfig& out_tls);
bool StoreExternalHttpResponse(int reqId, s32 status_code, const std::vector<u8>& raw_body,
                               const std::vector<std::pair<std::string, std::string>>& resp_headers,
                               const std::vector<std::pair<std::string, std::string>>& set_cookies,
                               const std::string& trailers_blob, s32 result_errno, s32 ssl_err,
                               u32 ssl_err_detail);
void CacheHttp301Redirect(int ctxId, const std::string& from_scheme, const std::string& from_host,
                          u16 from_port, const std::string& from_path, const std::string& to_scheme,
                          const std::string& to_host, u16 to_port, const std::string& to_path);
bool LookupHttp301Redirect(int ctxId, const std::string& from_scheme, const std::string& from_host,
                           u16 from_port, const std::string& from_path, std::string& to_scheme,
                           std::string& to_host, u16& to_port, std::string& to_path);
bool ResolveHttpRedirect(std::string_view current_scheme, std::string_view current_host,
                         u16 current_port, std::string_view location, s32 status_code,
                         s32 current_method, std::string& out_scheme, std::string& out_host,
                         u16& out_port, std::string& out_path, s32& out_next_method);
int ToLibreSslProtoVersion(int ps4_version);
u32 LibreSslVerifyErrorMask(long x509_err);
std::string Base64Encode(std::string_view input);
bool BuildHttpAuthHeader(int reqId, const HttpTlsConfig& tls, bool is_proxy_auth,
                         std::string_view challenge, std::string_view method, std::string_view path,
                         std::string& out_header_name, std::string& out_header_value);

void RegisterLib(HleModuleDefinition& module);
} // namespace Libraries::Http
